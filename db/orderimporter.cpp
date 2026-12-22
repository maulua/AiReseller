#include "db/orderimporter.h"
#include <QFile>
#include <QTextStream>
#include <QLocale>
#include <QHash>

OrderImporter::OrderImporter(DatabaseManager &db, FinanceRepo &finance)
    : m_db(db), m_finance(finance) {}

QStringList OrderImporter::parseCsvLine(const QString &line) {
    QStringList fields;
    QString current;
    bool inQuotes = false;
    for (int i = 0; i < line.size(); ++i) {
        QChar c = line[i];
        if (inQuotes) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') { current.append('"'); ++i; }
                else inQuotes = false;
            } else current.append(c);
        } else {
            if (c == '"') inQuotes = true;
            else if (c == ',') { fields.append(current); current.clear(); }
            else current.append(c);
        }
    }
    fields.append(current);
    return fields;
}

QDateTime OrderImporter::parseAmazonDateTime(const QString &raw) {
    QString s = raw.trimmed();
    int lastSpace = s.lastIndexOf(' ');
    if (lastSpace > 0) {
        QString tz = s.mid(lastSpace + 1);
        if (tz.size() == 3 && tz == tz.toUpper() && tz != "AM" && tz != "PM") {
            s = s.left(lastSpace).trimmed();
        }
    }
    QLocale cLoc(QLocale::C);
    QDateTime dt = cLoc.toDateTime(s, "MMM d, yyyy h:mm:ss AP");
    if (!dt.isValid()) dt = cLoc.toDateTime(s, "MMM dd, yyyy h:mm:ss AP");
    return dt.isValid() ? dt : QDateTime::currentDateTime();
}

double OrderImporter::parseMoney(const QString &raw) {
    QString s = raw.trimmed();
    s.remove(',');
    s.remove('$');
    return s.toDouble();
}

bool OrderImporter::addOrderWithFifoDeduction(const QString &platform,
                                              const QString &externalOrderId,
                                              const QString &platformSku,
                                              int qtyOrdered, double unitPrice,
                                              double shippingPaid, double taxCollected,
                                              const QDateTime &purchasedAt,
                                              const QString &settlementId,
                                              double sellingFees,
                                              double fbaFees,
                                              double otherFees,
                                              double taxWithheld,
                                              bool autoCreateMissingSku,
                                              const QString &autoTitle,
                                              bool *outAutoCreated,
                                              bool *outWentNegative) {
    if (outAutoCreated) *outAutoCreated = false;
    if (outWentNegative) *outWentNegative = false;

    QString pSku = platformSku.trimmed();
    QString orderExtId = externalOrderId.trimmed();
    if (qtyOrdered <= 0 || orderExtId.isEmpty() || pSku.isEmpty()) {
        m_db.setLastError("Order #, Platform SKU, and Qty > 0 are required.");
        return false;
    }

    QSqlDatabase db = m_db.database();
    QDateTime ts = purchasedAt.isValid() ? purchasedAt : QDateTime::currentDateTime();
    if (!db.transaction()) { m_db.setLastError(db.lastError().text()); return false; }

    QSqlQuery q(db);

    // 1. Resolve listing_id (auto-create Master SKU + listing if missing)
    qint64 listingId = 0;
    q.prepare("SELECT listing_id FROM marketplace_listings "
              "WHERE platform = :p AND platform_sku = :ps LIMIT 1");
    q.bindValue(":p", platform);
    q.bindValue(":ps", pSku);
    if (q.exec() && q.next()) {
        listingId = q.value(0).toLongLong();
        q.finish();
    } else if (autoCreateMissingSku) {
        q.finish();
        qint64 skuId = 0;
        q.prepare("SELECT sku_id FROM internal_skus WHERE sku_code = :code LIMIT 1");
        q.bindValue(":code", pSku);
        if (q.exec() && q.next()) {
            skuId = q.value(0).toLongLong();
            q.finish();
        } else {
            q.finish();
            QString title = autoTitle.trimmed().isEmpty() ? pSku : autoTitle.trimmed().left(250);
            q.prepare("INSERT INTO internal_skus "
                      "(sku_code, title, on_hand_qty, reserved_qty, reorder_point, is_active, created_at) "
                      "VALUES (:code, :title, 0, 0, 5, 1, NOW())");
            q.bindValue(":code", pSku);
            q.bindValue(":title", title);
            if (!q.exec()) { m_db.setLastError("Create SKU failed: " + q.lastError().text()); db.rollback(); return false; }
            skuId = m_db.lastInsertedId(q);
            if (skuId == 0) {
                QSqlQuery fQ(db);
                fQ.prepare("SELECT sku_id FROM internal_skus WHERE sku_code = :c LIMIT 1");
                fQ.bindValue(":c", pSku);
                if (fQ.exec() && fQ.next()) skuId = fQ.value(0).toLongLong();
            }
            if (skuId == 0) { m_db.setLastError("Could not read back sku_id."); db.rollback(); return false; }
            if (outAutoCreated) *outAutoCreated = true;
        }

        q.prepare("INSERT INTO marketplace_listings "
                  "(platform, account_code, platform_sku, external_id, listing_title, is_bundle, safety_buffer, sync_enabled) "
                  "VALUES (:p, 'MAIN', :ps, '', :title, 0, 0, 1)");
        q.bindValue(":p", platform);
        q.bindValue(":ps", pSku);
        q.bindValue(":title", autoTitle.trimmed().left(250));
        if (!q.exec()) { m_db.setLastError("Create listing failed: " + q.lastError().text()); db.rollback(); return false; }
        listingId = m_db.lastInsertedId(q);
        if (listingId == 0) {
            QSqlQuery fQ(db);
            fQ.prepare("SELECT listing_id FROM marketplace_listings WHERE platform = :p AND platform_sku = :ps LIMIT 1");
            fQ.bindValue(":p", platform);
            fQ.bindValue(":ps", pSku);
            if (fQ.exec() && fQ.next()) listingId = fQ.value(0).toLongLong();
        }
        if (listingId == 0) { m_db.setLastError("Could not read back listing_id."); db.rollback(); return false; }

        q.prepare("INSERT INTO listing_bundle_items (listing_id, sku_id, component_qty) VALUES (:lid, :sid, 1)");
        q.bindValue(":lid", listingId);
        q.bindValue(":sid", skuId);
        if (!q.exec()) { m_db.setLastError("Create bundle mapping failed: " + q.lastError().text()); db.rollback(); return false; }
    } else {
        m_db.setLastError(QString("No listing mapping for %1 / %2.").arg(platform, pSku));
        db.rollback();
        return false;
    }

    // 2. Load component master SKUs into memory and close cursor
    struct Comp { qint64 skuId; int neededQty; };
    QList<Comp> components;
    q.prepare("SELECT sku_id, component_qty FROM listing_bundle_items WHERE listing_id = :lid");
    q.bindValue(":lid", listingId);
    if (!q.exec()) { m_db.setLastError("Read components failed: " + q.lastError().text()); db.rollback(); return false; }
    while (q.next()) {
        components.append({ q.value(0).toLongLong(), q.value(1).toInt() * qtyOrdered });
    }
    q.finish();
    if (components.isEmpty()) {
        m_db.setLastError("Listing has no mapped Master SKU.");
        db.rollback();
        return false;
    }

    // 3. Insert or reuse order header
    double subtotal = unitPrice * qtyOrdered;
    qint64 orderId = 0;
    q.prepare("SELECT order_id FROM orders WHERE platform = :p AND external_order_id = :oid LIMIT 1");
    q.bindValue(":p", platform);
    q.bindValue(":oid", orderExtId);
    if (q.exec() && q.next()) {
        orderId = q.value(0).toLongLong();
        q.finish();
        q.prepare("UPDATE orders SET item_subtotal = item_subtotal + :sub, shipping_paid = shipping_paid + :ship, "
                  "tax_collected = tax_collected + :tax, marketplace_tax_remitted = marketplace_tax_remitted + :wht "
                  "WHERE order_id = :oid");
        q.bindValue(":sub", subtotal);
        q.bindValue(":ship", shippingPaid);
        q.bindValue(":tax", taxCollected);
        q.bindValue(":wht", taxWithheld);
        q.bindValue(":oid", orderId);
        if (!q.exec()) { m_db.setLastError("Update order failed: " + q.lastError().text()); db.rollback(); return false; }
    } else {
        q.finish();
        q.prepare("INSERT INTO orders (platform, account_code, external_order_id, purchased_at, order_status, "
                  "currency_code, item_subtotal, shipping_paid, tax_collected, marketplace_tax_remitted, imported_at) "
                  "VALUES (:p, 'MAIN', :oid, :dt, 'SHIPPED', 'USD', :sub, :ship, :tax, :wht, NOW())");
        q.bindValue(":p", platform);
        q.bindValue(":oid", orderExtId);
        q.bindValue(":dt", ts);
        q.bindValue(":sub", subtotal);
        q.bindValue(":ship", shippingPaid);
        q.bindValue(":tax", taxCollected);
        q.bindValue(":wht", taxWithheld);
        if (!q.exec()) { m_db.setLastError("Insert order failed: " + q.lastError().text()); db.rollback(); return false; }

        orderId = m_db.lastInsertedId(q);
        if (orderId == 0) {
            QSqlQuery findQ(db);
            findQ.prepare("SELECT order_id FROM orders WHERE platform = :p AND external_order_id = :oid LIMIT 1");
            findQ.bindValue(":p", platform);
            findQ.bindValue(":oid", orderExtId);
            if (findQ.exec() && findQ.next()) orderId = findQ.value(0).toLongLong();
        }
        if (orderId == 0) {
            m_db.setLastError("Inserted order but could not read back order_id.");
            db.rollback();
            return false;
        }
    }

    // 4. Insert order line
    q.prepare("INSERT INTO order_lines "
              "(order_id, external_line_id, listing_id, platform_sku, qty_ordered, unit_price, line_cogs, deducted_flag) "
              "VALUES (:oid, :ext, :lid, :ps, :q, :price, 0, 0)");
    q.bindValue(":oid", orderId);
    q.bindValue(":ext", pSku);
    q.bindValue(":lid", listingId);
    q.bindValue(":ps", pSku);
    q.bindValue(":q", qtyOrdered);
    q.bindValue(":price", unitPrice);
    if (!q.exec()) { m_db.setLastError("Insert order line failed: " + q.lastError().text()); db.rollback(); return false; }

    qint64 orderLineId = m_db.lastInsertedId(q);
    if (orderLineId == 0) {
        QSqlQuery findQ(db);
        findQ.prepare("SELECT order_line_id FROM order_lines WHERE order_id = :oid ORDER BY order_line_id DESC LIMIT 1");
        findQ.bindValue(":oid", orderId);
        if (findQ.exec() && findQ.next()) orderLineId = findQ.value(0).toLongLong();
    }
    if (orderLineId == 0) {
        m_db.setLastError("Inserted order line but could not read back order_line_id.");
        db.rollback();
        return false;
    }

    // 5. QODBC-safe FIFO lot deduction (read lots -> finish cursor -> update lots/movements/on_hand_qty)
    double totalCogs = 0.0;
    for (const Comp &comp : components) {
        int rem = comp.neededQty;

        struct LotRow { qint64 lotId; int avail; double cost; };
        QList<LotRow> lots;
        {
            QSqlQuery lotQ(db);
            lotQ.prepare("SELECT lot_id, qty_remaining, unit_cost FROM inventory_lots "
                         "WHERE sku_id = :sid AND qty_remaining > 0 "
                         "ORDER BY received_at ASC, lot_id ASC FOR UPDATE");
            lotQ.bindValue(":sid", comp.skuId);
            if (!lotQ.exec()) {
                m_db.setLastError("Read lots failed: " + lotQ.lastError().text());
                db.rollback();
                return false;
            }
            while (lotQ.next()) {
                lots.append({ lotQ.value(0).toLongLong(),
                             lotQ.value(1).toInt(),
                             lotQ.value(2).toDouble() });
            }
            lotQ.finish();
        }

        for (const LotRow &lot : lots) {
            if (rem <= 0) break;
            int take = qMin(rem, lot.avail);

            QSqlQuery upd(db);
            upd.prepare("UPDATE inventory_lots SET qty_remaining = qty_remaining - :t WHERE lot_id = :lid");
            upd.bindValue(":t", take);
            upd.bindValue(":lid", lot.lotId);
            if (!upd.exec()) {
                m_db.setLastError("Update lot failed: " + upd.lastError().text());
                db.rollback();
                return false;
            }

            upd.prepare("INSERT INTO inventory_movements "
                        "(sku_id, lot_id, movement_type, qty_delta, unit_cost, order_line_id, note, created_at) "
                        "VALUES (:sid, :lid, 'SALE', :d, :c, :olid, :note, :dt)");
            upd.bindValue(":sid", comp.skuId);
            upd.bindValue(":lid", lot.lotId);
            upd.bindValue(":d", -take);
            upd.bindValue(":c", lot.cost);
            upd.bindValue(":olid", orderLineId);
            upd.bindValue(":note", "Order " + orderExtId);
            upd.bindValue(":dt", ts);
            if (!upd.exec()) {
                m_db.setLastError("Insert movement failed: " + upd.lastError().text());
                db.rollback();
                return false;
            }

            totalCogs += take * lot.cost;
            rem -= take;
        }

        if (rem > 0) {
            if (outWentNegative) *outWentNegative = true;
            QSqlQuery sQ(db);
            sQ.prepare("INSERT INTO inventory_movements "
                       "(sku_id, lot_id, movement_type, qty_delta, unit_cost, order_line_id, note, created_at) "
                       "VALUES (:sid, NULL, 'SALE', :d, 0, :olid, :note, :dt)");
            sQ.bindValue(":sid", comp.skuId);
            sQ.bindValue(":d", -rem);
            sQ.bindValue(":olid", orderLineId);
            sQ.bindValue(":note", "SHORTAGE / UNCOSTED - Order " + orderExtId);
            sQ.bindValue(":dt", ts);
            if (!sQ.exec()) {
                m_db.setLastError("Insert shortage movement failed: " + sQ.lastError().text());
                db.rollback();
                return false;
            }
        }

        QSqlQuery skuUpd(db);
        skuUpd.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty - :q WHERE sku_id = :sid");
        skuUpd.bindValue(":q", comp.neededQty);
        skuUpd.bindValue(":sid", comp.skuId);
        if (!skuUpd.exec()) {
            m_db.setLastError("Update SKU on_hand_qty failed: " + skuUpd.lastError().text());
            db.rollback();
            return false;
        }
    }

    // 6. Save exact FIFO COGS on line
    q.prepare("UPDATE order_lines SET line_cogs = :c, deducted_flag = 1 WHERE order_line_id = :olid");
    q.bindValue(":c", totalCogs);
    q.bindValue(":olid", orderLineId);
    if (!q.exec()) {
        m_db.setLastError("Update order line COGS failed: " + q.lastError().text());
        db.rollback();
        return false;
    }

    // 7. Record SALE + FEE transactions
    QString txnBase = orderExtId + "-" + pSku;
    if (subtotal + shippingPaid != 0.0) {
        if (!m_finance.addTransaction(platform, "SALE", subtotal + shippingPaid, "SALE-" + txnBase,
                                      QString("Order %1 (%2 x%3)").arg(orderExtId, pSku).arg(qtyOrdered),
                                      ts, settlementId, orderId)) {
            db.rollback();
            return false;
        }
    }
    double totalFees = qAbs(sellingFees) + qAbs(fbaFees) + qAbs(otherFees);
    if (totalFees > 0.0) {
        if (!m_finance.addTransaction(platform, "FEE", totalFees, "FEE-" + txnBase,
                                      QString("Selling/FBA/Other fees for %1").arg(orderExtId),
                                      ts, settlementId, orderId)) {
            db.rollback();
            return false;
        }
    }

    if (!db.commit()) {
        m_db.setLastError("Commit failed: " + db.lastError().text());
        db.rollback();
        return false;
    }
    return true;
}

AmazonImportResult OrderImporter::importAmazonUnifiedCsv(const QString &filePath, bool autoCreateMissingSkus) {
    AmazonImportResult res;
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) { res.log = "Cannot open file: " + filePath; return res; }

    QTextStream in(&file);
    QHash<QString, int> col;
    bool headerFound = false;
    int lineNum = 0;

    while (!in.atEnd()) {
        QString line = in.readLine();
        lineNum++;
        if (line.trimmed().isEmpty()) continue;

        QStringList fields = parseCsvLine(line);
        if (!headerFound) {
            if (fields.size() >= 10 && fields[0].trimmed().compare("date/time", Qt::CaseInsensitive) == 0) {
                for (int i = 0; i < fields.size(); ++i) col[fields[i].trimmed().toLower()] = i;
                headerFound = true;
            }
            continue;
        }

        auto get = [&](const QString &name) -> QString {
            int idx = col.value(name.toLower(), -1);
            return (idx >= 0 && idx < fields.size()) ? fields[idx].trimmed() : QString();
        };

        QString rawType = get("type");
        if (rawType.compare("Transfer", Qt::CaseInsensitive) == 0) { res.skippedTransfers++; continue; }

        QString settlementId = get("settlement id");
        QString orderId = get("order id");
        QString sku = get("sku");
        QString desc = get("description");
        QDateTime postedAt = parseAmazonDateTime(get("date/time"));
        int qty = get("quantity").toInt();
        double prodSales = parseMoney(get("product sales"));
        double shipCred = parseMoney(get("shipping credits"));
        double prodTax = parseMoney(get("product sales tax"));
        double taxWithheld = qAbs(parseMoney(get("marketplace withheld tax")));
        double total = parseMoney(get("total"));

        if (rawType.compare("Order", Qt::CaseInsensitive) == 0 && !orderId.isEmpty() && !sku.isEmpty()) {
            if (m_finance.txnExists("AMAZON", "SALE-" + orderId + "-" + sku)) { res.skippedDuplicates++; continue; }
            if (qty <= 0) qty = 1;
            bool ac = false, neg = false;
            if (addOrderWithFifoDeduction("AMAZON", orderId, sku, qty, prodSales / qty, shipCred, prodTax,
                                          postedAt, settlementId, parseMoney(get("selling fees")),
                                          parseMoney(get("fba fees")), parseMoney(get("other transaction fees")),
                                          taxWithheld, autoCreateMissingSkus, desc, &ac, &neg)) {
                res.ordersImported++;
                if (ac) res.skusAutoCreated++;
                if (neg) res.negativeStockHits++;
            } else {
                res.failedRows++;
                res.log += QString("Line %1 (%2): %3\n").arg(lineNum).arg(orderId, m_db.lastError());
            }
            continue;
        }

        QString txnType = "FEE";
        double amt = qAbs(total);
        if (rawType.compare("Refund", Qt::CaseInsensitive) == 0) { txnType = "REFUND"; amt = qAbs(prodSales + shipCred); }
        else if (rawType.compare("Shipping Services", Qt::CaseInsensitive) == 0) { txnType = "SHIPPING_LABEL"; amt = -total; }
        else if (rawType.compare("Adjustment", Qt::CaseInsensitive) == 0 ||
                 rawType.compare("SAFE-T reimbursement", Qt::CaseInsensitive) == 0) { txnType = "SALE"; amt = total; }
        else if (rawType.compare("FBA Transaction fees", Qt::CaseInsensitive) == 0 ||
                 rawType.compare("Service Fee", Qt::CaseInsensitive) == 0) { txnType = "FEE"; amt = -total; }

        QString extTxnId = QString("AMZ-%1-%2-%3").arg(settlementId, rawType, QString::number(lineNum));
        if (!orderId.isEmpty()) extTxnId += "-" + orderId;
        if (m_finance.txnExists("AMAZON", extTxnId)) { res.skippedDuplicates++; continue; }

        QString note = sku.isEmpty() ? desc : QString("[%1] %2").arg(sku, desc);
        if (m_finance.addTransaction("AMAZON", txnType, amt, extTxnId, note, postedAt, settlementId)) res.txnsImported++;
        else { res.failedRows++; res.log += QString("Line %1 (%2): %3\n").arg(lineNum).arg(rawType, m_db.lastError()); }
    }

    if (!headerFound) res.log = "Could not find Amazon 'date/time' header row in CSV.";
    return res;
}

int OrderImporter::importOrdersCsv(const QString &filePath, int &failedCount, QString &errorLog) {
    failedCount = 0; errorLog.clear(); int imported = 0;
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) { errorLog = "Cannot open file: " + filePath; return 0; }

    QTextStream in(&file);
    int lineNum = 0;
    while (!in.atEnd()) {
        QString line = in.readLine().trimmed();
        lineNum++;
        if (line.isEmpty()) continue;
        QStringList cols = parseCsvLine(line);
        if (lineNum == 1 && cols[0].trimmed().compare("platform", Qt::CaseInsensitive) == 0) continue;
        if (cols.size() < 5) { failedCount++; errorLog += QString("Line %1: < 5 columns.\n").arg(lineNum); continue; }

        if (addOrderWithFifoDeduction(cols[0].trimmed().toUpper(), cols[1].trimmed(), cols[2].trimmed(),
                                      cols[3].trimmed().toInt(), parseMoney(cols[4]),
                                      cols.size() > 5 ? parseMoney(cols[5]) : 0.0,
                                      cols.size() > 6 ? parseMoney(cols[6]) : 0.0)) imported++;
        else { failedCount++; errorLog += QString("Line %1 (%2): %3\n").arg(lineNum).arg(cols[1], m_db.lastError()); }
    }
    return imported;
}

bool OrderImporter::deleteOrderAndRevert(qint64 orderId) {
    QSqlDatabase db = m_db.database();
    if (!db.transaction()) {
        m_db.setLastError(db.lastError().text());
        return false;
    }

    // 1. Read order_line_ids for this order (close cursor before updates)
    QList<qint64> lineIds;
    {
        QSqlQuery q(db);
        q.prepare("SELECT order_line_id FROM order_lines WHERE order_id = :oid");
        q.bindValue(":oid", orderId);
        if (!q.exec()) {
            m_db.setLastError("Read order lines failed: " + q.lastError().text());
            db.rollback();
            return false;
        }
        while (q.next()) lineIds.append(q.value(0).toLongLong());
        q.finish();
    }

    // 2. For each line, read its SALE movements and restore exact FIFO lots + on_hand_qty
    for (qint64 lineId : lineIds) {
        struct MovRow { qint64 movId; qint64 skuId; qint64 lotId; int delta; };
        QList<MovRow> movs;
        {
            QSqlQuery mq(db);
            mq.prepare("SELECT movement_id, sku_id, COALESCE(lot_id, 0), qty_delta "
                       "FROM inventory_movements "
                       "WHERE order_line_id = :olid AND movement_type = 'SALE'");
            mq.bindValue(":olid", lineId);
            if (!mq.exec()) {
                m_db.setLastError("Read movements failed: " + mq.lastError().text());
                db.rollback();
                return false;
            }
            while (mq.next()) {
                movs.append({ mq.value(0).toLongLong(),
                             mq.value(1).toLongLong(),
                             mq.value(2).toLongLong(),
                             mq.value(3).toInt() });
            }
            mq.finish();
        }

        for (const MovRow &m : movs) {
            int restoreQty = -m.delta; // SALE deltas are negative
            if (restoreQty <= 0) continue;

            if (m.lotId > 0) {
                QSqlQuery lq(db);
                lq.prepare("UPDATE inventory_lots SET qty_remaining = qty_remaining + :r "
                           "WHERE lot_id = :lid");
                lq.bindValue(":r", restoreQty);
                lq.bindValue(":lid", m.lotId);
                if (!lq.exec()) {
                    m_db.setLastError("Restore lot failed: " + lq.lastError().text());
                    db.rollback();
                    return false;
                }
            }

            QSqlQuery sq(db);
            sq.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty + :r "
                       "WHERE sku_id = :sid");
            sq.bindValue(":r", restoreQty);
            sq.bindValue(":sid", m.skuId);
            if (!sq.exec()) {
                m_db.setLastError("Restore SKU qty failed: " + sq.lastError().text());
                db.rollback();
                return false;
            }

            QSqlQuery dq(db);
            dq.prepare("DELETE FROM inventory_movements WHERE movement_id = :mid");
            dq.bindValue(":mid", m.movId);
            if (!dq.exec()) {
                m_db.setLastError("Delete movement failed: " + dq.lastError().text());
                db.rollback();
                return false;
            }
        }
    }

    // 3. Remove linked SALE/FEE transactions, order_lines, and order header
    QSqlQuery q(db);
    q.prepare("DELETE FROM transactions WHERE order_id = :oid");
    q.bindValue(":oid", orderId);
    if (!q.exec()) {
        m_db.setLastError("Delete order transactions failed: " + q.lastError().text());
        db.rollback();
        return false;
    }

    q.prepare("DELETE FROM order_lines WHERE order_id = :oid");
    q.bindValue(":oid", orderId);
    if (!q.exec()) {
        m_db.setLastError("Delete order lines failed: " + q.lastError().text());
        db.rollback();
        return false;
    }

    q.prepare("DELETE FROM orders WHERE order_id = :oid");
    q.bindValue(":oid", orderId);
    if (!q.exec()) {
        m_db.setLastError("Delete order failed: " + q.lastError().text());
        db.rollback();
        return false;
    }

    if (!db.commit()) {
        m_db.setLastError("Commit failed: " + db.lastError().text());
        db.rollback();
        return false;
    }
    return true;
}

bool OrderImporter::importAmazonSettlementTsv(const QString &filePath,
                                              int *insertedOut,
                                              int *skippedOut,
                                              double *expectedPayoutOut,
                                              double *importedNetOut) {
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        m_db.setLastError("Cannot open file: " + filePath);
        return false;
    }

    QTextStream in(&f);
    if (in.atEnd()) {
        m_db.setLastError("File is empty.");
        return false;
    }

    // Header row (tab-delimited)
    const QStringList header = in.readLine().split('\t');
    auto col = [&](const QString &name) -> int { return header.indexOf(name); };

    const int iSetId = col("settlement-id");
    const int iTotal = col("total-amount");
    const int iCurr  = col("currency");
    const int iType  = col("transaction-type");
    const int iOrdId = col("order-id");
    const int iAmtTp = col("amount-type");
    const int iAmtDs = col("amount-description");
    const int iAmt   = col("amount");
    const int iPost  = col("posted-date-time");
    const int iPostD = col("posted-date");
    const int iItem  = col("order-item-code");
    const int iSku   = col("sku");

    if (iSetId < 0 || iAmt < 0 || iType < 0) {
        m_db.setLastError("Not a valid Amazon Settlement V2 TSV file.");
        return false;
    }

    QSqlDatabase db = m_db.database();
    if (!db.transaction()) {
        m_db.setLastError(db.lastError().text());
        return false;
    }

    int inserted = 0, skipped = 0, rowIdx = 0;
    double expectedPayout = 0.0, importedNet = 0.0;

    while (!in.atEnd()) {
        const QString line = in.readLine();
        if (line.trimmed().isEmpty()) continue;
        ++rowIdx;

        const QStringList cols = line.split('\t');
        auto get = [&](int idx) -> QString {
            return (idx >= 0 && idx < cols.size()) ? cols[idx].trimmed() : QString();
        };

        const QString settlementId = get(iSetId);
        const QString txnTypeRaw   = get(iType);
        const QString totalStr     = get(iTotal);

        // Row 2 summary line has total-amount and blank transaction-type
        if (txnTypeRaw.isEmpty() && !totalStr.isEmpty()) {
            expectedPayout = totalStr.toDouble();
            continue;
        }

        const QString amtType = get(iAmtTp);
        const QString amtDesc = get(iAmtDs);
        const double amount   = get(iAmt).toDouble();

        // Skip zero-net Marketplace Facilitator tax pass-through rows
        if (amtType == "ItemWithheldTax" ||
            (amtType == "ItemPrice" && (amtDesc == "Tax" || amtDesc == "ShippingTax"))) {
            ++skipped;
            continue;
        }

        // Map to clean P&L txn_type
        QString mappedType = "FEE";
        if (txnTypeRaw == "Order" && amtType == "ItemPrice") mappedType = "SALE";
        else if (txnTypeRaw == "Refund" && amtType == "ItemPrice") mappedType = "REFUND";
        else if (amtDesc.contains("Shipping label", Qt::CaseInsensitive)) mappedType = "SHIPPING_LABEL";
        else if (amtDesc.contains("Adjustment", Qt::CaseInsensitive)) mappedType = "ADJUSTMENT";
        else if (txnTypeRaw == "FBAFees" || amtDesc.contains("Subscription", Qt::CaseInsensitive)
                 || amtType == "ItemFees") mappedType = "FEE";

        const QString orderNum = get(iOrdId);
        const QString itemCode = get(iItem);
        const QString sku      = get(iSku);
        const QString curr     = get(iCurr).isEmpty() ? "USD" : get(iCurr);

        QString dtStr = get(iPost);
        dtStr.remove(" UTC");
        QDateTime postedAt = QDateTime::fromString(dtStr, "yyyy-MM-dd HH:mm:ss");
        if (!postedAt.isValid())
            postedAt = QDateTime::fromString(get(iPostD), "yyyy-MM-dd");
        if (!postedAt.isValid())
            postedAt = QDateTime::currentDateTime();

        const QString extTxnId = QString("AMZ_STLM_%1_%2_%3_%4_%5")
                                     .arg(settlementId).arg(rowIdx).arg(orderNum).arg(itemCode).arg(amtDesc);

        // Skip if already imported
        {
            QSqlQuery chk(db);
            chk.prepare("SELECT 1 FROM transactions WHERE external_txn_id = :x LIMIT 1");
            chk.bindValue(":x", extTxnId);
            if (chk.exec() && chk.next()) {
                chk.finish();
                ++skipped;
                importedNet += amount;
                continue;
            }
            chk.finish();
        }

        // Link to existing order_id if present (optional)
        QVariant orderIdVar;
        if (!orderNum.isEmpty()) {
            QSqlQuery oq(db);
            oq.prepare("SELECT order_id FROM orders WHERE platform='AMAZON' AND external_order_id=:o LIMIT 1");
            oq.bindValue(":o", orderNum);
            if (oq.exec() && oq.next()) orderIdVar = oq.value(0);
            oq.finish();
        }

        const QString desc = QString("%1 | %2 | %3%4")
                                 .arg(txnTypeRaw, amtType, amtDesc, sku.isEmpty() ? "" : " | SKU: " + sku);

        QSqlQuery ins(db);
        ins.prepare("INSERT INTO transactions "
                    "(platform, external_txn_id, order_id, settlement_id, posted_at, "
                    " txn_type, amount, currency_code, description) "
                    "VALUES ('AMAZON', :ext, :oid, :sid, :dt, :tp, :amt, :cur, :desc)");
        ins.bindValue(":ext", extTxnId);
        ins.bindValue(":oid", orderIdVar);
        ins.bindValue(":sid", settlementId);
        ins.bindValue(":dt", postedAt);
        ins.bindValue(":tp", mappedType);
        ins.bindValue(":amt", amount);
        ins.bindValue(":cur", curr);
        ins.bindValue(":desc", desc.left(255));
        if (!ins.exec()) {
            m_db.setLastError("Insert settlement row failed: " + ins.lastError().text());
            db.rollback();
            return false;
        }

        ++inserted;
        importedNet += amount;
    }

    if (!db.commit()) {
        m_db.setLastError("Commit failed: " + db.lastError().text());
        db.rollback();
        return false;
    }

    if (insertedOut) *insertedOut = inserted;
    if (skippedOut) *skippedOut = skipped;
    if (expectedPayoutOut) *expectedPayoutOut = expectedPayout;
    if (importedNetOut) *importedNetOut = importedNet;
    return true;
}

