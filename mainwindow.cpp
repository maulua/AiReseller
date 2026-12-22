#include "mainwindow.h"
#include "ui/uihelpers.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QColor>
#include <QCompleter>
#include <QDate>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHash>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QList>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QSortFilterProxyModel>
#include <QSplitter>
#include <QSqlError>
#include <QSqlQuery>
#include <QStatusBar>
#include <QStringConverter>
#include <QStringList>
#include <QTabWidget>
#include <QTextStream>
#include <QVBoxLayout>
#include <cmath>
#include <QDateTimeEdit>

namespace {

// RFC-4180 CSV line parser (handles quoted fields with commas & escaped quotes)
QStringList parseCsvLine(const QString &line) {
    QStringList fields;
    QString cur;
    bool inQuotes = false;
    for (int i = 0; i < line.size(); ++i) {
        const QChar c = line[i];
        if (inQuotes) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    cur.append('"');
                    ++i;
                } else {
                    inQuotes = false;
                }
            } else {
                cur.append(c);
            }
        } else {
            if (c == '"') {
                inQuotes = true;
            } else if (c == ',') {
                fields.append(cur.trimmed());
                cur.clear();
            } else {
                cur.append(c);
            }
        }
    }
    fields.append(cur.trimmed());
    return fields;
}

double parseMoney(const QString &raw) {
    QString s = raw.trimmed();
    s.remove(',').remove('$');
    if (s.isEmpty()) return 0.0;
    bool ok = false;
    const double v = s.toDouble(&ok);
    return ok ? v : 0.0;
}

// Locale-safe parser for "Nov 1, 2026 6:17:56 PM PST"
QDateTime parseAmzDateTime(const QString &raw) {
    QString s = raw.trimmed();
    if (s.isEmpty()) return QDateTime();
    static const QRegularExpression tzRe(R"(\s+[A-Z]{2,5}$)");
    s.remove(tzRe);
    QDateTime dt = QLocale::c().toDateTime(s, "MMM d, yyyy h:mm:ss AP");
    if (!dt.isValid())
        dt = QLocale::c().toDateTime(s, "MMM dd, yyyy h:mm:ss AP");
    if (!dt.isValid())
        dt = QLocale::c().toDateTime(s, "MMM d, yyyy hh:mm:ss AP");
    if (!dt.isValid())
        dt = QDateTime::fromString(s, Qt::ISODate);
    return dt;
}

QString mapAmzTxnType(const QString &csvType, QSet<QString> *unknownOut = nullptr) {
    const QString t = csvType.trimmed().toLower();
    if (t == "order") return "SALE";
    if (t == "refund") return "REFUND";
    if (t == "fba transaction fees") return "FBA_FEE";
    if (t == "service fee" || t == "adjustment" || t == "debt") return "OTHER_FEE";
    if (t == "shipping services") return "SHIPPING_LABEL";
    if (t == "transfer") return "PAYOUT";
    if (t.contains("chargeback") || t.contains("a-to-z")) return "CHARGEBACK";
    if (t.contains("ad") || t.contains("sponsored")) return "AD_SPEND";

    if (unknownOut && !t.isEmpty()) unknownOut->insert(csvType.trimmed());
    return "OTHER_FEE";
}

QString typeTagForExtId(const QString &txnType) {
    if (txnType == "SHIPPING_LABEL") return "SHIPLBL";
    if (txnType == "FBA_FEE") return "FBAFEE";
    if (txnType == "OTHER_FEE") return "OTHERFEE";
    if (txnType == "PAYOUT") return "PAYOUT";
    return txnType;

}
void optimizeTableView(QTableView *t) {
    if (!t) return;
    t->setWordWrap(false);
    t->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    t->verticalHeader()->setDefaultSectionSize(24);
    t->setVerticalScrollMode(QAbstractItemView::ScrollPerItem);
    t->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    t->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    t->setAlternatingRowColors(true);
}

} // namespace

class SkuColorProxyModel : public QSortFilterProxyModel {
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;

    void setOnlyNegative(bool only) {
        if (m_onlyNegative == only) return;
        m_onlyNegative = only;
        invalidateFilter();
    }

    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override {
        if ((role == Qt::BackgroundRole || role == Qt::ForegroundRole) && index.isValid() && sourceModel()) {
            QModelIndex src = mapToSource(index);
            int r = src.row();
            int onHand = sourceModel()->index(r, 4).data().toInt();   // On Hand
            int lotCount = sourceModel()->index(r, 8).data().toInt(); // Lots

            if (onHand < 0 && lotCount == 0) {
                return (role == Qt::BackgroundRole) ? QColor("#ffd6d6") : QColor("#7a0b0b");
            }
            if (onHand < 0 && lotCount > 0) {
                return (role == Qt::BackgroundRole) ? QColor("#fff3cd") : QColor("#664d03");
            }
        }
        return QSortFilterProxyModel::data(index, role);
    }

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override {
        if (m_onlyNegative && sourceModel()) {
            int onHand = sourceModel()->index(sourceRow, 4, sourceParent).data().toInt();
            if (onHand >= 0) return false;
        }
        return QSortFilterProxyModel::filterAcceptsRow(sourceRow, sourceParent);
    }

private:
    bool m_onlyNegative = false;
};

// Shared FIFO inventory deduction + missing/negative SKU helper.
static bool deductSaleFifo(QSqlDatabase &db,
                           DatabaseManager &dbMgr,
                           const QString &platform,
                           const QString &platformSku,
                           const QString &fallbackTitle,
                           int qtySold,
                           const QString &note,
                           const QDateTime &eventTime,
                           int *outAutoCreatedSkus = nullptr,
                           int *outNegativeHits = nullptr) {
    if (platformSku.trimmed().isEmpty() || qtySold <= 0) return true;

    struct Comp { qint64 skuId; int qty; };
    QList<Comp> targets;

    // 1. Check marketplace_listings -> listing_bundle_items first (handles bundles & aliased SKUs)
    {
        QSqlQuery mq(db);
        mq.prepare("SELECT bi.sku_id, bi.component_qty "
                   "FROM marketplace_listings ml "
                   "JOIN listing_bundle_items bi ON bi.listing_id = ml.listing_id "
                   "WHERE ml.platform = :p AND ml.platform_sku = :psku");
        mq.bindValue(":p", platform);
        mq.bindValue(":psku", platformSku.trimmed());
        if (mq.exec()) {
            while (mq.next()) {
                int cQty = mq.value(1).toInt();
                targets.append({mq.value(0).toLongLong(), (cQty > 0 ? cQty : 1) * qtySold});
            }
        }
        mq.finish();
    }

    // 2. Fallback: match internal_skus directly by sku_code (or auto-create missing SKU)
    if (targets.isEmpty()) {
        qint64 skuId = 0;
        {
            QSqlQuery sq(db);
            sq.prepare("SELECT sku_id FROM internal_skus WHERE sku_code = :code LIMIT 1");
            sq.bindValue(":code", platformSku.trimmed());
            if (sq.exec() && sq.next()) skuId = sq.value(0).toLongLong();
            sq.finish();
        }
        if (skuId == 0) {
            QSqlQuery ins(db);
            ins.prepare("INSERT INTO internal_skus (sku_code, title, on_hand_qty, reorder_point, is_active) "
                        "VALUES (:code, :title, 0, 5, 1)");
            ins.bindValue(":code", platformSku.trimmed());
            ins.bindValue(":title", fallbackTitle.isEmpty() ? platformSku.trimmed() : fallbackTitle.left(200));
            if (!ins.exec()) return false;
            skuId = dbMgr.lastInsertedId(ins);
            ins.finish();
            if (outAutoCreatedSkus) ++(*outAutoCreatedSkus);
        }
        targets.append({skuId, qtySold});
    }

    // 3. Deduct from oldest FIFO lots; log any shortage as uncosted SALE so Backfill/Recost fixes COGS later
    for (const Comp &comp : targets) {
        int remaining = comp.qty;
        QSqlQuery lotQ(db);
        lotQ.prepare("SELECT lot_id, qty_remaining, unit_cost "
                     "FROM inventory_lots "
                     "WHERE sku_id = :sid AND qty_remaining > 0 "
                     "ORDER BY received_at ASC, lot_id ASC");
        lotQ.bindValue(":sid", comp.skuId);
        if (!lotQ.exec()) return false;

        struct LotRow { qint64 id; int rem; double cost; };
        QList<LotRow> lots;
        while (lotQ.next()) {
            lots.append({lotQ.value(0).toLongLong(), lotQ.value(1).toInt(), lotQ.value(2).toDouble()});
        }
        lotQ.finish();

        for (const LotRow &lot : lots) {
            if (remaining <= 0) break;
            int take = qMin(remaining, lot.rem);

            QSqlQuery updLot(db);
            updLot.prepare("UPDATE inventory_lots SET qty_remaining = qty_remaining - :t WHERE lot_id = :lid");
            updLot.bindValue(":t", take);
            updLot.bindValue(":lid", lot.id);
            if (!updLot.exec()) return false;

            QSqlQuery mv(db);
            mv.prepare("INSERT INTO inventory_movements "
                       "(sku_id, lot_id, movement_type, qty_delta, unit_cost, note, created_at) "
                       "VALUES (:sid, :lid, 'SALE', :d, :cost, :note, :dt)");
            mv.bindValue(":sid", comp.skuId);
            mv.bindValue(":lid", lot.id);
            mv.bindValue(":d", -take);
            mv.bindValue(":cost", lot.cost);
            mv.bindValue(":note", note.left(255));
            mv.bindValue(":dt", eventTime.isValid() ? eventTime : QDateTime::currentDateTime());
            if (!mv.exec()) return false;

            remaining -= take;
        }

        if (remaining > 0) {
            QSqlQuery mv(db);
            mv.prepare("INSERT INTO inventory_movements "
                       "(sku_id, lot_id, movement_type, qty_delta, unit_cost, note, created_at) "
                       "VALUES (:sid, NULL, 'SALE', :d, NULL, :note, :dt)");
            mv.bindValue(":sid", comp.skuId);
            mv.bindValue(":d", -remaining);
            mv.bindValue(":note", (note + " [shortage]").left(255));
            mv.bindValue(":dt", eventTime.isValid() ? eventTime : QDateTime::currentDateTime());
            if (!mv.exec()) return false;
            if (outNegativeHits) ++(*outNegativeHits);
        }

        QSqlQuery updSku(db);
        updSku.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty - :q WHERE sku_id = :sid");
        updSku.bindValue(":q", comp.qty);
        updSku.bindValue(":sid", comp.skuId);
        if (!updSku.exec()) return false;
    }
    return true;
}
static QStringList parseRfc4180Line(const QString &line)
{
    QStringList fields;
    QString cur;
    bool inQuotes = false;
    for (int i = 0; i < line.size(); ++i) {
        const QChar ch = line[i];
        if (inQuotes) {
            if (ch == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    cur.append('"');
                    ++i;
                } else {
                    inQuotes = false;
                }
            } else {
                cur.append(ch);
            }
        } else {
            if (ch == '"') {
                inQuotes = true;
            } else if (ch == ',') {
                fields.append(cur);
                cur.clear();
            } else if (ch != '\r') {
                cur.append(ch);
            }
        }
    }
    fields.append(cur);
    return fields;
}

static double parseEbayNum(const QString &raw)
{
    QString s = raw.trimmed();
    if (s.isEmpty() || s == "--") return 0.0;
    s.remove('$').remove(',');
    bool ok = false;
    const double v = s.toDouble(&ok);
    return ok ? v : 0.0;
}

static QDate parseEbayDate(const QString &raw)
{
    const QString s = raw.trimmed();
    if (s.isEmpty() || s == "--") return QDate();
    QDate d = QLocale::c().toDate(s, "MMM d, yyyy");
    if (!d.isValid()) d = QLocale::c().toDate(s, "MMM dd, yyyy");
    if (!d.isValid()) d = QDate::fromString(s, Qt::ISODate);
    return d;
}

void MainWindow::onImportEbayCsv()
{
    const QString path = QFileDialog::getOpenFileName(
        this, "Select eBay Transaction Report CSV", QString(), "CSV Files (*.csv);;All Files (*)");
    if (path.isEmpty()) return;

    QDialog optsDlg(this);
    optsDlg.setWindowTitle(tr("eBay Import Options"));
    auto *vbox = new QVBoxLayout(&optsDlg);
    auto *chkSyncInv = new QCheckBox(
        tr("Sync inventory movements (uncheck when re-importing)"), &optsDlg);
    chkSyncInv->setChecked(false);
    vbox->addWidget(chkSyncInv);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &optsDlg);
    connect(btns, &QDialogButtonBox::accepted, &optsDlg, &QDialog::accept);
    connect(btns, &QDialogButtonBox::rejected, &optsDlg, &QDialog::reject);
    vbox->addWidget(btns);

    if (optsDlg.exec() != QDialog::Accepted) return;
    const bool syncInventory = chkSyncInv->isChecked();

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QMessageBox::warning(this, "Import Error", "Could not open file:\n" + path);
        return;
    }

    QTextStream in(&f);
    in.setEncoding(QStringConverter::Utf8);

    // 1. Scan past the 11-line eBay preamble to the header row
    QMap<QString, int> col;
    while (!in.atEnd()) {
        const QString line = in.readLine();
        if (line.contains("Transaction creation date") && line.contains("Net amount")) {
            const QStringList hdr = parseRfc4180Line(line);
            for (int i = 0; i < hdr.size(); ++i)
                col.insert(hdr[i].trimmed().toLower(), i);
            break;
        }
    }

    if (col.isEmpty()) {
        QMessageBox::warning(this, "Import Error",
                             "Could not find the eBay 'Transaction creation date' header row.");
        return;
    }

    auto getCol = [&](const QStringList &row, const QString &name) -> QString {
        const int idx = col.value(name.toLower(), -1);
        if (idx < 0 || idx >= row.size()) return QString();
        const QString v = row[idx].trimmed();
        return (v == "--") ? QString() : v;
    };

    QSqlDatabase db = m_db.database();
    if (!db.isOpen()) {
        QMessageBox::warning(this, "Database Error", "Database is not connected.");
        return;
    }

    db.transaction();

    int inserted = 0;
    int skippedDup = 0;
    int skippedHold = 0;
    int skippedCharge = 0;
    int skippedPurchase = 0;
    double purchaseTotal = 0.0;
    int backfilledRows = 0;
    int skusCreated = 0;
    int negativeHits = 0;
    bool firstErrLogged = false;
    QSet<QString> supplyOrdersAdded;
    QSet<QString> unknownTypes;

    struct EbaySaleRow {
        QString orderId;
        QString itemId;
        QString title;
        int qty;
        QDate posted;
    };
    QList<EbaySaleRow> ebaySales;

    const QVariant nullStr{QMetaType(QMetaType::QString)};

    auto insertTxn = [&](const QString &extTxnId,
                         const QString &orderId,
                         const QString &platformSku,
                         int qty,
                         const QString &fulfillment,
                         const QString &shipState,
                         const QString &settlementId,
                         const QDate &postedDate,
                         const QString &txnType,
                         double amount,
                         double productSales,
                         double shippingCredits,
                         double sellingFees,
                         double fbaFees,
                         double otherFees,
                         double salesTax,
                         const QString &currency,
                         const QString &desc,
                         const QString &txnStatus,
                         const QDate &releaseDate) -> bool {
        if (qAbs(amount) < 0.0001 && qAbs(productSales) < 0.0001 && qAbs(sellingFees) < 0.0001)
            return false;

        {
            QSqlQuery qChk(db);
            if (!qChk.prepare("SELECT 1 FROM transactions WHERE platform = 'EBAY' AND external_txn_id = ? LIMIT 1")) {
                if (!firstErrLogged) {
                    qWarning() << "[EBAY PREP CHK]" << qChk.lastError().text();
                    firstErrLogged = true;
                }
                return false;
            }
            qChk.addBindValue(extTxnId.left(120));
            if (!qChk.exec()) {
                if (!firstErrLogged) {
                    qWarning() << "[EBAY EXEC CHK]" << qChk.lastError().text();
                    firstErrLogged = true;
                }
                return false;
            }
            if (qChk.next()) {
                ++skippedDup;
                return false;
            }
        }

        {
            QSqlQuery qIns(db);
            const QString sql =
                "INSERT INTO transactions "
                "(platform, external_txn_id, external_order_id, platform_sku, quantity, "
                " fulfillment, ship_state, settlement_id, posted_at, txn_type, amount, "
                " product_sales, shipping_credits, selling_fees, fba_fees, other_fees, "
                " sales_tax, currency_code, description, txn_status, release_date) "
                "VALUES ('EBAY', ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";
            if (!qIns.prepare(sql)) {
                if (!firstErrLogged) {
                    qWarning() << "[EBAY PREP INS]" << qIns.lastError().text();
                    firstErrLogged = true;
                }
                return false;
            }

            qIns.addBindValue(extTxnId.left(120));                                                 // 1
            qIns.addBindValue(orderId.isEmpty() ? nullStr : QVariant(orderId.left(64)));           // 2
            qIns.addBindValue(platformSku.isEmpty() ? nullStr : QVariant(platformSku.left(128)));  // 3
            qIns.addBindValue(qty);                                                                // 4
            qIns.addBindValue(fulfillment.isEmpty() ? nullStr : QVariant(fulfillment.left(32)));   // 5
            qIns.addBindValue(shipState.isEmpty() ? nullStr : QVariant(shipState.left(32)));       // 6
            qIns.addBindValue(settlementId.isEmpty() ? nullStr : QVariant(settlementId.left(100)));// 7
            qIns.addBindValue(postedDate.toString("yyyy-MM-dd") + " 00:00:00");                    // 8
            qIns.addBindValue(txnType);                                                            // 9
            qIns.addBindValue(amount);                                                             // 10
            qIns.addBindValue(productSales);                                                       // 11
            qIns.addBindValue(shippingCredits);                                                    // 12
            qIns.addBindValue(sellingFees);                                                        // 13
            qIns.addBindValue(fbaFees);                                                            // 14
            qIns.addBindValue(otherFees);                                                          // 15
            qIns.addBindValue(salesTax);                                                           // 16
            qIns.addBindValue(currency.isEmpty() ? QStringLiteral("USD") : currency.left(3));      // 17
            qIns.addBindValue(desc.left(255));                                                     // 18
            qIns.addBindValue(txnStatus.isEmpty() ? nullStr : QVariant(txnStatus.left(32)));       // 19
            qIns.addBindValue(releaseDate.isValid()
                                  ? QVariant(releaseDate.toString("yyyy-MM-dd") + " 00:00:00")
                                  : nullStr);                                                      // 20

            if (!qIns.exec()) {
                if (!firstErrLogged) {
                    qWarning() << "[EBAY EXEC INS]" << qIns.lastError().text() << extTxnId;
                    firstErrLogged = true;
                }
                return false;
            }
            ++inserted;
            return true;
        }
        return false;
    };

    // 2. Process transaction rows
    int rowNum = 0;
    while (!in.atEnd()) {
        const QString line = in.readLine();
        if (line.trimmed().isEmpty()) continue;
        const QStringList r = parseRfc4180Line(line);
        if (r.size() < 15) continue;
        ++rowNum;

        const QDate posted = parseEbayDate(getCol(r, "Transaction creation date"));
        if (!posted.isValid()) continue;

        const QString typeRaw = getCol(r, "Type");
        const QString typeLow = typeRaw.toLower();
        const QString orderId = getCol(r, "Order number");
        const QString shipState = getCol(r, "Ship to province/region/state");
        const QString payoutId = getCol(r, "Payout ID");
        const QDate payoutDate = parseEbayDate(getCol(r, "Payout date"));
        const QString payoutStatus = getCol(r, "Payout status");
        const QString itemId = getCol(r, "Item ID");
        const QString txnId = getCol(r, "Transaction ID");
        const QString title = getCol(r, "Item title");
        const QString refId = getCol(r, "Reference ID");
        const QString descRaw = getCol(r, "Description");
        const QString currency = getCol(r, "Transaction currency");

        const int qty = qMax(0, getCol(r, "Quantity").toInt());
        const double netAmt = parseEbayNum(getCol(r, "Net amount"));
        const double itemSub = parseEbayNum(getCol(r, "Item subtotal"));
        const double buyerShip = parseEbayNum(getCol(r, "Shipping and handling"));
        const double sellerTax = parseEbayNum(getCol(r, "Seller collected tax"));
        const double ebayTax = parseEbayNum(getCol(r, "eBay collected tax"));
        const double fvfFixed = parseEbayNum(getCol(r, "Final Value Fee - fixed"));
        const double fvfVar = parseEbayNum(getCol(r, "Final Value Fee - variable"));
        const double regFee = parseEbayNum(getCol(r, "Regulatory operating fee"));
        const double inadFee = parseEbayNum(getCol(r, "Very high \"item not as described\" fee"));
        const double belowStdFee = parseEbayNum(getCol(r, "Below standard performance fee"));
        const double intlFee = parseEbayNum(getCol(r, "International fee"));
        const double charityFee = parseEbayNum(getCol(r, "Charity donation"));
        const double depositFee = parseEbayNum(getCol(r, "Deposit processing fee"));
        const double grossAmt = parseEbayNum(getCol(r, "Gross transaction amount"));

        const double sellingFees = fvfFixed + fvfVar;
        const double otherFees = regFee + inadFee + belowStdFee + intlFee + charityFee + depositFee;
        const double totalTax = sellerTax + ebayTax;

        const QString baseKey = !txnId.isEmpty() ? txnId
                                                 : (!refId.isEmpty() ? QString("%1_%2").arg(orderId, refId)
                                                                     : QString("%1_%2_%3").arg(posted.toString("yyyyMMdd"), typeLow, QString::number(rowNum)));

        // Non-P&L cash-flow rows
        if (typeLow == "hold") {
            ++skippedHold;
            continue;
        }
        if (typeLow == "charge") {
            ++skippedCharge;
            continue;
        }
        if (typeLow == "purchase") {
            ++skippedPurchase;
            purchaseTotal += netAmt;
            continue;
        }
        if (typeLow == "transfer" || typeLow == "reserve" || typeLow == "withheld tax") {
            continue;
        }

        if (typeLow == "order") {
            const double prodSales = (qAbs(itemSub) >= 0.0001) ? itemSub : grossAmt;
            insertTxn("EBAY_SALE_" + baseKey, orderId, itemId, qty,
                      "FBM", shipState, payoutId, posted, "SALE",
                      netAmt, prodSales, buyerShip, sellingFees, 0.0, otherFees,
                      totalTax, currency, title, payoutStatus, payoutDate);

            // Auto-add -$1.50 supply charge once per distinct non-zero Order
            if (!orderId.isEmpty() && qAbs(grossAmt) >= 0.0001 && !supplyOrdersAdded.contains(orderId)) {
                supplyOrdersAdded.insert(orderId);
                insertTxn("EBAY_SUP_" + orderId, orderId, itemId, 0,
                          "FBM", shipState, payoutId, posted, "OTHER_FEE",
                          -1.50, 0.0, 0.0, 0.0, 0.0, -1.50,
                          0.0, currency, "Supply fee ($1.50): " + orderId, payoutStatus, payoutDate);
            }

            if (syncInventory && !orderId.isEmpty() && !itemId.isEmpty() && qty > 0) {
                ebaySales.append({orderId, itemId, title, qty, posted});
            }
        } else if (typeLow == "refund") {
            const QString refLabel = refId.isEmpty() ? ("Refund: " + title) : (refId + " " + title);
            insertTxn("EBAY_REF_" + baseKey, orderId, itemId, 0,
                      "FBM", shipState, payoutId, posted, "REFUND",
                      netAmt, grossAmt, 0.0, sellingFees, 0.0, otherFees,
                      totalTax, currency, refLabel, payoutStatus, payoutDate);
        } else if (typeLow == "payout" || typeLow == "secondary payout") {
            const QString pKey = payoutId.isEmpty() ? baseKey : payoutId;
            insertTxn("EBAY_PAYOUT_" + pKey, orderId, QString(), 0,
                      QString(), QString(), payoutId, posted, "PAYOUT",
                      netAmt, 0.0, 0.0, 0.0, 0.0, 0.0,
                      0.0, currency, descRaw.isEmpty() ? "eBay Payout" : descRaw, payoutStatus, payoutDate);
        } else if (typeLow == "shipping label") {
            insertTxn("EBAY_LBL_" + baseKey, orderId, itemId, 0,
                      "FBM", shipState, payoutId, posted, "SHIPPING_LABEL",
                      netAmt, 0.0, 0.0, 0.0, 0.0, netAmt,
                      0.0, currency, descRaw.isEmpty() ? "eBay shipping label" : descRaw, payoutStatus, payoutDate);
        } else if (typeLow == "other fee" || typeLow == "adjustment"
                   || typeLow == "claim" || typeLow == "payment dispute") {
            insertTxn("EBAY_MISC_" + baseKey, orderId, itemId, 0,
                      QString(), shipState, payoutId, posted, "OTHER_FEE",
                      netAmt, 0.0, 0.0, 0.0, 0.0, netAmt,
                      0.0, currency, descRaw.isEmpty() ? (typeRaw + ": " + refId) : descRaw, payoutStatus, payoutDate);
        } else {
            unknownTypes.insert(typeRaw);
            insertTxn("EBAY_RAW_" + baseKey, orderId, itemId, 0,
                      QString(), shipState, payoutId, posted, "OTHER_FEE",
                      netAmt, 0.0, 0.0, 0.0, 0.0, netAmt,
                      0.0, currency, "[RAW: " + typeRaw + "] " + (descRaw.isEmpty() ? refId : descRaw),
                      payoutStatus, payoutDate);
        }
    }

    // 3. Backfill platform_sku on eBay REFUND, OTHER_FEE & SHIPPING_LABEL (e.g. Veeqo) rows
    {
        QSqlQuery qBf(db);
        if (qBf.exec(
                "UPDATE transactions t "
                "JOIN ( "
                "  SELECT external_order_id, MAX(platform_sku) AS sku "
                "  FROM transactions "
                "  WHERE platform = 'EBAY' AND txn_type = 'SALE' "
                "    AND external_order_id IS NOT NULL AND platform_sku IS NOT NULL "
                "  GROUP BY external_order_id "
                ") s ON s.external_order_id = t.external_order_id "
                "SET t.platform_sku = s.sku "
                "WHERE t.platform = 'EBAY' "
                "  AND t.txn_type IN ('REFUND', 'REFERRAL_FEE', 'OTHER_FEE', 'SHIPPING_LABEL') "
                "  AND (t.platform_sku IS NULL OR t.platform_sku = '')"
                )) {
            backfilledRows = qBf.numRowsAffected();
        }
    }

    // 4. Auto-create Master SKUs, eBay marketplace_listings, and listing_bundle_items links
    {
        QSqlQuery qSync(db);
        qSync.exec(
            "INSERT IGNORE INTO internal_skus (sku_code, title, on_hand_qty, is_active) "
            "SELECT LEFT(t.platform_sku, 64), "
            "       LEFT(COALESCE(NULLIF(MAX(t.description), ''), t.platform_sku), 255), 0, 1 "
            "FROM transactions t "
            "WHERE t.platform = 'EBAY' AND t.txn_type = 'SALE' "
            "  AND t.platform_sku IS NOT NULL AND t.platform_sku <> '' "
            "GROUP BY t.platform_sku"
            );
        qSync.clear();

        qSync.exec(
            "INSERT INTO marketplace_listings (platform, account_code, platform_sku, external_id, listing_title) "
            "SELECT 'EBAY', 'MAIN', t.platform_sku, t.platform_sku, LEFT(MAX(t.description), 255) "
            "FROM transactions t "
            "WHERE t.platform = 'EBAY' AND t.txn_type = 'SALE' "
            "  AND t.platform_sku IS NOT NULL AND t.platform_sku <> '' "
            "  AND NOT EXISTS ( "
            "      SELECT 1 FROM marketplace_listings ml "
            "      WHERE ml.platform = 'EBAY' AND ml.platform_sku = t.platform_sku "
            "  ) "
            "GROUP BY t.platform_sku"
            );
        qSync.clear();

        qSync.exec(
            "INSERT IGNORE INTO listing_bundle_items (listing_id, sku_id, component_qty) "
            "SELECT ml.listing_id, s.sku_id, 1 "
            "FROM marketplace_listings ml "
            "JOIN internal_skus s ON s.sku_code = LEFT(ml.platform_sku, 64) "
            "WHERE ml.platform = 'EBAY' "
            "  AND NOT EXISTS ( "
            "      SELECT 1 FROM listing_bundle_items lbi "
            "      WHERE lbi.listing_id = ml.listing_id "
            "  )"
            );
    }

    // 5. Deduct eBay SALE rows from FIFO inventory (runs after Step 4 mappings exist)
    if (syncInventory) {
        for (const EbaySaleRow &s : ebaySales) {
            bool alreadyDeducted = false;
            {
                QSqlQuery qChk(db);
                qChk.prepare("SELECT 1 FROM inventory_movements "
                             "WHERE movement_type = 'SALE' AND note LIKE ? LIMIT 1");
                qChk.addBindValue(QString("%%%1%%").arg(s.orderId));
                if (qChk.exec()) alreadyDeducted = qChk.next();
                qChk.finish();
            }

            if (!alreadyDeducted) {
                const QDateTime eventTime = s.posted.startOfDay();
                if (!deductSaleFifo(db, m_db, "EBAY", s.itemId, s.title, s.qty,
                                    QString("EBAY CSV %1").arg(s.orderId),
                                    eventTime, &skusCreated, &negativeHits)) {
                    db.rollback();
                    f.close();
                    QMessageBox::warning(this, "eBay Import Rolled Back",
                                         QString("FIFO inventory deduction failed for order %1 (item %2).")
                                             .arg(s.orderId, s.itemId));
                    return;
                }
            }
        }
    }

    db.commit();
    f.close();
    refreshAll();

    QString summary = QString(
                          "Inserted: %1 rows\n"
                          "Duplicates skipped: %2\n"
                          "Backfilled SKUs (Refund/Shipping): %3\n"
                          "Sync Inventory: %4\n"
                          "SKUs created (deduction): %5 | Negative hits: %6\n"
                          "Skipped non-P&L rows: %7 Holds, %8 Bank Refund Charges, %9 eBay-Balance Purchases ($%10)"
                          ).arg(inserted)
                          .arg(skippedDup)
                          .arg(backfilledRows)
                          .arg(syncInventory ? tr("Yes") : tr("No"))
                          .arg(skusCreated)
                          .arg(negativeHits)
                          .arg(skippedHold)
                          .arg(skippedCharge)
                          .arg(skippedPurchase)
                          .arg(QString::number(qAbs(purchaseTotal), 'f', 2));

    if (!unknownTypes.isEmpty()) {
        summary += "\n\nUnrecognized eBay types (imported as OTHER_FEE):\n- "
                   + QStringList(unknownTypes.begin(), unknownTypes.end()).join("\n- ");
    }

    QMessageBox::information(this, "eBay Import Complete", summary);
}




MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent), m_inv(m_db), m_finance(m_db), m_importer(m_db, m_finance) {
    setWindowTitle("AiReseller - Inventory & Finance Manager (aidb)");
    resize(1380, 820);

    m_lowStockModel = new QSqlQueryModel(this);
    m_inventoryModel = new QSqlQueryModel(this);
    m_lotsModel = new QSqlQueryModel(this);
    m_listingsModel = new QSqlQueryModel(this);
    m_ordersModel = new QSqlQueryModel(this);
    m_txnModel = new QSqlQueryModel(this);
    m_expenseModel = new QSqlQueryModel(this);
    m_taxModel = new QSqlQueryModel(this);

    auto *tabs = new QTabWidget(this);
    tabs->addTab(buildDashboardTab(), "Dashboard");
    tabs->addTab(buildInventoryTab(), "Inventory && Restock");
    tabs->addTab(buildListingsTab(), "Listing Mapping");
    tabs->addTab(buildOrdersTab(), "Orders");
    tabs->addTab(buildEntriesTab(), "Transactions && Expenses");
    tabs->addTab(buildProfitLossTab(), "Profit && Loss");
    setCentralWidget(tabs);

    if (m_db.connect()) {
        statusBar()->showMessage("Connected to MariaDB: aidb");
        refreshAll();
        emit m_plGroupBy->currentIndexChanged(m_plGroupBy->currentIndex());
    } else {
        QMessageBox::critical(this, "Database Error", "Could not connect to aidb:\n" + m_db.lastError());
    }

    connect(tabs, &QTabWidget::currentChanged, this, [this](int idx) {
        if (idx == 5 && m_plGroupBy) {
            emit m_plGroupBy->currentIndexChanged(m_plGroupBy->currentIndex());
        }
    });
}

MainWindow::~MainWindow() = default;

QWidget* MainWindow::buildDashboardTab() {
    auto *w = new QWidget;
    auto *layout = new QVBoxLayout(w);

    auto *top = new QHBoxLayout;
    top->addWidget(new QLabel("Tax Year:"));
    m_yearSpin = new QSpinBox;
    m_yearSpin->setRange(2020, 2035);
    m_yearSpin->setValue(QDate::currentDate().year());
    top->addWidget(m_yearSpin);

    auto *btnRefresh = new QPushButton("Refresh Data");
    connect(btnRefresh, &QPushButton::clicked, this, &MainWindow::refreshAll);
    connect(m_yearSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::refreshAll);
    top->addWidget(btnRefresh);

    auto *btnAmz = new QPushButton("Import Amazon Orders CSV...");
    connect(btnAmz, &QPushButton::clicked, this, &MainWindow::onImportAmazonCsv);
    top->addWidget(btnAmz);

    auto *btnTxnFees = new QPushButton("Import Amazon Txns && Fees CSV...");
    connect(btnTxnFees, &QPushButton::clicked, this, &MainWindow::onImportSettlement);
    top->addWidget(btnTxnFees);

    auto *btnVeeqo = new QPushButton("Import Veeqo Shipping CSV...");
    connect(btnVeeqo, &QPushButton::clicked, this, &MainWindow::onImportVeeqoShipping);
    top->addWidget(btnVeeqo);

    auto *btnRecost = new QPushButton("Recost Uncosted Sales (FIFO)");
    connect(btnRecost, &QPushButton::clicked, this, &MainWindow::onRecostUncostedSales);
    top->addWidget(btnRecost);

    top->addStretch();
    layout->addLayout(top);

    auto *grid = new QGridLayout;
    grid->addWidget(UiHelpers::makeKpiCard("Active SKUs", m_lblTotalSkus), 0, 0);
    grid->addWidget(UiHelpers::makeKpiCard("Low / Negative Stock", m_lblLowStock), 0, 1);
    grid->addWidget(UiHelpers::makeKpiCard("Orders (Year)", m_lblOrders), 0, 2);
    grid->addWidget(UiHelpers::makeKpiCard("Gross Sales", m_lblGrossSales), 1, 0);
    grid->addWidget(UiHelpers::makeKpiCard("Operating Expenses", m_lblExpenses), 1, 1);
    grid->addWidget(UiHelpers::makeKpiCard("Estimated Net Profit", m_lblNetProfit), 1, 2);
    layout->addLayout(grid);

    auto *grp = new QGroupBox("Low & Negative Stock Monitor (Right-click row to Receive / Adjust)");
    auto *gl = new QVBoxLayout(grp);
    m_lowStockTable = UiHelpers::makeTableView(m_lowStockModel);
    m_lowStockTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_lowStockTable, &QTableView::customContextMenuRequested, this, &MainWindow::onLowStockContextMenu);
    gl->addWidget(m_lowStockTable);
    layout->addWidget(grp, 1);
    return w;
}

QWidget* MainWindow::buildInventoryTab() {
    auto *w = new QWidget;
    auto *layout = new QVBoxLayout(w);

    auto *forms = new QHBoxLayout;
    auto *skuBox = new QGroupBox("Add New Internal SKU");
    skuBox->setMaximumWidth(520);
    auto *sf = new QFormLayout(skuBox);
    m_skuCode = new QLineEdit; m_skuTitle = new QLineEdit;
    m_skuBrand = new QLineEdit; m_skuBin = new QLineEdit;
    m_skuReorder = new QSpinBox; m_skuReorder->setRange(0, 10000); m_skuReorder->setValue(5);
    auto *btnSku = new QPushButton("Add SKU");
    btnSku->setMaximumWidth(180);
    connect(btnSku, &QPushButton::clicked, this, &MainWindow::onAddSku);
    sf->addRow("SKU Code:", m_skuCode); sf->addRow("Title:", m_skuTitle);
    sf->addRow("Brand:", m_skuBrand); sf->addRow("Bin:", m_skuBin);
    sf->addRow("Reorder Pt:", m_skuReorder); sf->addRow("", btnSku);
    forms->addWidget(skuBox);

    auto *lotBox = new QGroupBox("Receive Inventory Stock (FIFO Lot)");
    lotBox->setMaximumWidth(560);
    auto *lf = new QFormLayout(lotBox);
    m_lotSku = new QComboBox;
    m_lotSku->setMinimumWidth(300);
    m_lotSku->setEditable(true);
    m_lotSku->setInsertPolicy(QComboBox::NoInsert);
    m_lotSku->lineEdit()->setPlaceholderText("Type SKU or item name...");
    if (auto *comp = m_lotSku->completer()) {
        comp->setCompletionMode(QCompleter::PopupCompletion);
        comp->setFilterMode(Qt::MatchContains);
        comp->setCaseSensitivity(Qt::CaseInsensitive);
    }

    auto *lotItemDesc = new QLineEdit(lotBox);
    lotItemDesc->setObjectName("lotItemDesc");
    lotItemDesc->setPlaceholderText("Auto-fills from SKU (edit to update title)");
    connect(m_lotSku, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this, lotItemDesc](int idx) {
                if (idx < 0 || !m_lotSku) {
                    lotItemDesc->clear();
                    return;
                }
                const QString sku = m_lotSku->itemData(idx, Qt::UserRole).toString().trimmed();
                if (sku.isEmpty() || !m_db.isConnected()) {
                    lotItemDesc->clear();
                    return;
                }
                QSqlQuery q(m_db.database());
                q.prepare("SELECT title FROM internal_skus WHERE sku_code = :c LIMIT 1");
                q.bindValue(":c", sku);
                if (q.exec() && q.next())
                    lotItemDesc->setText(q.value(0).toString());
                else
                    lotItemDesc->clear();
                q.finish();
            });

    m_lotQty = new QSpinBox; m_lotQty->setRange(1, 100000);
    m_lotCost = new QDoubleSpinBox; m_lotCost->setRange(0, 100000); m_lotCost->setDecimals(2); m_lotCost->setPrefix("$ ");
    auto *lotReceivedDate = new QDateTimeEdit(QDateTime::currentDateTime(), lotBox);
    lotReceivedDate->setObjectName("lotReceivedDate");
    lotReceivedDate->setCalendarPopup(true);
    lotReceivedDate->setDisplayFormat("yyyy-MM-dd HH:mm");
    m_lotRef = new QLineEdit; m_lotNote = new QLineEdit;
    auto *btnLot = new QPushButton("Receive Stock");
    btnLot->setMaximumWidth(180);
    connect(btnLot, &QPushButton::clicked, this, &MainWindow::onReceiveLot);
    lf->addRow("Master SKU:", m_lotSku);
    lf->addRow("Item Desc:", lotItemDesc);
    lf->addRow("Qty Received:", m_lotQty);
    lf->addRow("Unit Cost:", m_lotCost);
    lf->addRow("Received:", lotReceivedDate);
    lf->addRow("PO / Ref:", m_lotRef);
    lf->addRow("Note:", m_lotNote);
    lf->addRow("", btnLot);
    forms->addWidget(lotBox);
    forms->addStretch();
    layout->addLayout(forms);

    auto *splitter = new QSplitter(Qt::Horizontal);

    auto *sb = new QGroupBox("Master SKUs (Right-click: Receive / Adjust / Edit / Merge)");
    auto *sl = new QVBoxLayout(sb);
    auto *skuBar = new QHBoxLayout;
    auto *skuSearch = new QLineEdit;
    skuSearch->setPlaceholderText("Search SKU, title, brand, or bin...");
    skuSearch->setClearButtonEnabled(true);
    auto *chkOnlyNeg = new QCheckBox("Negative Stock Only (< 0)");
    skuBar->addWidget(skuSearch, 1);
    skuBar->addWidget(chkOnlyNeg);
    sl->addLayout(skuBar);

    auto *skuProxy = new SkuColorProxyModel(this);
    m_skuProxy = skuProxy;
    m_skuProxy->setSourceModel(m_inventoryModel);
    m_skuProxy->setFilterKeyColumn(-1);
    m_skuProxy->setFilterCaseSensitivity(Qt::CaseInsensitive);
    connect(skuSearch, &QLineEdit::textChanged,
            m_skuProxy, &QSortFilterProxyModel::setFilterFixedString);
    connect(chkOnlyNeg, &QCheckBox::toggled, skuProxy, [skuProxy](bool on) {
        skuProxy->setOnlyNegative(on);
    });


    m_skuTable = UiHelpers::makeTableView(m_skuProxy);
    m_skuTable->setContextMenuPolicy(Qt::CustomContextMenu);
    m_skuTable->setWordWrap(false);
    m_skuTable->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_skuTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    m_skuTable->horizontalHeader()->setStretchLastSection(false);
    connect(m_skuTable, &QTableView::customContextMenuRequested, this, &MainWindow::onSkuContextMenu);
    sl->addWidget(m_skuTable);
    splitter->addWidget(sb);

    auto *lb = new QGroupBox("Inbound Stock Lots (Right-click: Edit Cost/Qty, Date, or Delete)");
    auto *ll = new QVBoxLayout(lb);
    auto *lotsBar = new QHBoxLayout;
    auto *lotsSearch = new QLineEdit;
    lotsSearch->setPlaceholderText("Search SKU, item name / description, PO / receipt, or date...");
    lotsSearch->setClearButtonEnabled(true);
    auto *btnRecost = new QPushButton("Recost Uncosted Sales (FIFO)");
    connect(btnRecost, &QPushButton::clicked, this, &MainWindow::onRecostUncostedSales);
    lotsBar->addWidget(lotsSearch, 1);
    lotsBar->addWidget(btnRecost);
    ll->addLayout(lotsBar);

    m_lotsProxy = new QSortFilterProxyModel(this);
    m_lotsProxy->setSourceModel(m_lotsModel);
    m_lotsProxy->setFilterKeyColumn(-1);
    m_lotsProxy->setFilterCaseSensitivity(Qt::CaseInsensitive);
    connect(lotsSearch, &QLineEdit::textChanged,
            m_lotsProxy, &QSortFilterProxyModel::setFilterFixedString);

    m_lotsTable = UiHelpers::makeTableView(m_lotsProxy);
    m_lotsTable->setContextMenuPolicy(Qt::CustomContextMenu);
    m_lotsTable->setWordWrap(false);
    m_lotsTable->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_lotsTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    m_lotsTable->horizontalHeader()->setStretchLastSection(false);
    connect(m_lotsTable, &QTableView::customContextMenuRequested, this, &MainWindow::onLotsContextMenu);
    ll->addWidget(m_lotsTable);
    splitter->addWidget(lb);

    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);
    splitter->setSizes({950, 600});
    layout->addWidget(splitter, 1);
    return w;
}

QWidget* MainWindow::buildListingsTab() {
    auto *w = new QWidget;
    auto *layout = new QVBoxLayout(w);

    auto *box = new QGroupBox("Map Platform Listing to Master SKU");
    auto *f = new QFormLayout(box);
    m_mapPlatform = new QComboBox; m_mapPlatform->addItems({"AMAZON", "EBAY", "WALMART"});
    m_mapPlatformSku = new QLineEdit; m_mapExternalId = new QLineEdit; m_mapTitle = new QLineEdit;
    m_mapMasterSku = new QComboBox; m_mapMasterSku->setMinimumWidth(360);
    m_mapQty = new QSpinBox; m_mapQty->setRange(1, 1000); m_mapQty->setValue(1);
    auto *btn = new QPushButton("Save Listing Mapping");
    connect(btn, &QPushButton::clicked, this, &MainWindow::onMapListing);
    f->addRow("Platform:", m_mapPlatform); f->addRow("Platform SKU:", m_mapPlatformSku);
    f->addRow("External ID:", m_mapExternalId); f->addRow("Title:", m_mapTitle);
    f->addRow("Master SKU:", m_mapMasterSku); f->addRow("Qty / Sale:", m_mapQty);
    f->addRow("", btn);
    layout->addWidget(box);

    auto *tb = new QGroupBox("Active Mappings (Right-click: Change Mapping, Receive, or Adjust)");
    auto *tl = new QVBoxLayout(tb);
    m_listingsTable = UiHelpers::makeTableView(m_listingsModel);
    m_listingsTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_listingsTable, &QTableView::customContextMenuRequested, this, &MainWindow::onListingContextMenu);
    tl->addWidget(m_listingsTable);
    layout->addWidget(tb, 1);
    return w;
}

QWidget* MainWindow::buildOrdersTab() {
    auto *w = new QWidget;
    auto *layout = new QVBoxLayout(w);

    auto *box = new QGroupBox("Add Manual Order or Import Reports (Right-click row to Edit Status)");
    auto *g = new QGridLayout(box);
    m_ordPlatform = new QComboBox; m_ordPlatform->addItems({"AMAZON", "EBAY", "WALMART"});
    m_ordExternalId = new QLineEdit;
    m_ordPlatformSku = new QComboBox; m_ordPlatformSku->setMinimumWidth(260);
    connect(m_ordPlatform, &QComboBox::currentTextChanged, this, &MainWindow::refreshOrderSkuList);

    m_ordQty = new QSpinBox; m_ordQty->setRange(1, 10000); m_ordQty->setValue(1);
    m_ordUnitPrice = new QDoubleSpinBox; m_ordUnitPrice->setRange(0, 1000000); m_ordUnitPrice->setDecimals(2); m_ordUnitPrice->setPrefix("$ ");
    m_ordShipping = new QDoubleSpinBox; m_ordShipping->setRange(0, 100000); m_ordShipping->setDecimals(2); m_ordShipping->setPrefix("$ ");
    m_ordTax = new QDoubleSpinBox; m_ordTax->setRange(0, 100000); m_ordTax->setDecimals(2); m_ordTax->setPrefix("$ ");

    g->addWidget(new QLabel("Platform:"), 0, 0); g->addWidget(m_ordPlatform, 0, 1);
    g->addWidget(new QLabel("Order #:"), 0, 2); g->addWidget(m_ordExternalId, 0, 3);
    g->addWidget(new QLabel("Platform SKU:"), 0, 4); g->addWidget(m_ordPlatformSku, 0, 5);
    g->addWidget(new QLabel("Qty:"), 1, 0); g->addWidget(m_ordQty, 1, 1);
    g->addWidget(new QLabel("Unit Price:"), 1, 2); g->addWidget(m_ordUnitPrice, 1, 3);
    g->addWidget(new QLabel("Shipping:"), 1, 4); g->addWidget(m_ordShipping, 1, 5);
    g->addWidget(new QLabel("Tax:"), 2, 0); g->addWidget(m_ordTax, 2, 1);

    auto *bOrd = new QPushButton("Add Order && Deduct FIFO");
    connect(bOrd, &QPushButton::clicked, this, &MainWindow::onAddOrder);
    auto *bAmz = new QPushButton("Import Amazon Unified CSV...");
    connect(bAmz, &QPushButton::clicked, this, &MainWindow::onImportAmazonCsv);
    auto *bSim = new QPushButton("Import Simple CSV...");
    connect(bSim, &QPushButton::clicked, this, &MainWindow::onImportOrdersCsv);
    g->addWidget(bOrd, 2, 2); g->addWidget(bAmz, 2, 3, 1, 2); g->addWidget(bSim, 2, 5);

    layout->addWidget(box);
    m_ordersTable = UiHelpers::makeTableView(m_ordersModel);
    m_ordersTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_ordersTable, &QTableView::customContextMenuRequested, this, &MainWindow::onOrdersContextMenu);
    layout->addWidget(m_ordersTable, 1);
    return w;
}

QWidget* MainWindow::buildEntriesTab() {
    auto *w = new QWidget;
    auto *layout = new QVBoxLayout(w);

    auto *forms = new QHBoxLayout;
    auto *tb = new QGroupBox("Add Marketplace Transaction");
    auto *tf = new QFormLayout(tb);
    m_txnPlatform = new QComboBox; m_txnPlatform->addItems({"AMAZON", "EBAY", "WALMART"});
    m_txnType = new QComboBox;
    m_txnType->addItems({"SALE", "REFUND", "REFERRAL_FEE", "FBA_FEE", "OTHER_FEE",
                         "SHIPPING_LABEL", "AD_SPEND", "CHARGEBACK", "PAYOUT"});
    m_txnAmount = new QDoubleSpinBox; m_txnAmount->setRange(-1000000, 1000000); m_txnAmount->setDecimals(2); m_txnAmount->setPrefix("$ ");
    m_txnSku = new QComboBox; m_txnSku->setMinimumWidth(220);
    m_txnQty = new QSpinBox; m_txnQty->setRange(0, 10000); m_txnQty->setValue(0);
    m_txnRef = new QLineEdit; m_txnDesc = new QLineEdit;
    auto *bt = new QPushButton("Save Transaction");
    connect(bt, &QPushButton::clicked, this, &MainWindow::onAddTransaction);
    tf->addRow("Platform:", m_txnPlatform); tf->addRow("Type:", m_txnType);
    tf->addRow("Amount:", m_txnAmount);
    tf->addRow("SKU (optional):", m_txnSku);
    tf->addRow("Qty (for stock):", m_txnQty);
    tf->addRow("Ref / Order #:", m_txnRef);
    tf->addRow("Description:", m_txnDesc); tf->addRow("", bt);
    forms->addWidget(tb);

    auto *eb = new QGroupBox("Add Operating Expense");
    auto *ef = new QFormLayout(eb);
    m_expDate = new QDateEdit(QDate::currentDate()); m_expDate->setCalendarPopup(true);
    m_expCategory = new QComboBox; m_expCategory->addItems({"SUPPLIES", "SOFTWARE", "POSTAGE", "STORAGE", "MILEAGE", "EQUIPMENT", "OTHER"});
    m_expVendor = new QLineEdit; m_expSchedC = new QLineEdit; m_expReceipt = new QLineEdit; m_expNotes = new QLineEdit;
    m_expAmount = new QDoubleSpinBox; m_expAmount->setRange(0, 1000000); m_expAmount->setDecimals(2); m_expAmount->setPrefix("$ ");
    auto *be = new QPushButton("Save Expense");
    connect(be, &QPushButton::clicked, this, &MainWindow::onAddExpense);
    ef->addRow("Date:", m_expDate); ef->addRow("Category:", m_expCategory);
    ef->addRow("Vendor:", m_expVendor); ef->addRow("Amount:", m_expAmount);
    ef->addRow("Schedule C:", m_expSchedC); ef->addRow("Receipt:", m_expReceipt);
    ef->addRow("Notes:", m_expNotes); ef->addRow("", be);
    forms->addWidget(eb);
    layout->addLayout(forms);

    auto *tables = new QHBoxLayout;
    auto *g1 = new QGroupBox("Recent Transactions (Right-click: Edit / Delete)");
    auto *l1 = new QVBoxLayout(g1);

    auto *txnBtnBar = new QHBoxLayout;
    auto *importTxnFeesBtn = new QPushButton("Import Amazon Txns && Fees CSV...", this);
    connect(importTxnFeesBtn, &QPushButton::clicked, this, &MainWindow::onImportSettlement);
    auto *importVeeqoBtn = new QPushButton("Import Veeqo Shipping CSV...", this);
    connect(importVeeqoBtn, &QPushButton::clicked, this, &MainWindow::onImportVeeqoShipping);
    auto *btnImportWm = new QPushButton(tr("Import Walmart CSV"), this);
    connect(btnImportWm, &QPushButton::clicked, this, &MainWindow::onImportWalmartCsv);
    auto *btnImportEbay = new QPushButton("Import eBay CSV...");
    connect(btnImportEbay, &QPushButton::clicked, this, &MainWindow::onImportEbayCsv);

    txnBtnBar->addWidget(importTxnFeesBtn);
    txnBtnBar->addWidget(importVeeqoBtn);
    txnBtnBar->addWidget(btnImportWm);
    txnBtnBar->addWidget(btnImportEbay);
    txnBtnBar->addStretch();
    l1->addLayout(txnBtnBar);

    const QDate today = QDate::currentDate();
    const int curYr = today.year();

    auto *txnQuickBar = new QHBoxLayout;
    auto *txnPeriod = new QComboBox;
    txnPeriod->addItems({"Year", "Month", "Last 2 Weeks", "Week", "Day", "Custom"});
    auto *btnPrev = new QPushButton("<"); btnPrev->setFixedWidth(30);
    auto *btnNext = new QPushButton(">"); btnNext->setFixedWidth(30);
    auto *btnToday      = new QPushButton("Today");
    auto *btnThisWeek   = new QPushButton("This Week");
    auto *btnLastWeek   = new QPushButton("Last Week");
    auto *btnLast2Weeks = new QPushButton("Last 2 Weeks");
    auto *btnThisMonth  = new QPushButton("This Month");
    auto *btnLastMonth  = new QPushButton("Last Month");
    auto *btnThisYear   = new QPushButton("This Year");

    txnQuickBar->addWidget(new QLabel("Period:"));
    txnQuickBar->addWidget(txnPeriod);
    txnQuickBar->addWidget(btnPrev);
    txnQuickBar->addWidget(btnNext);
    txnQuickBar->addSpacing(8);
    txnQuickBar->addWidget(btnToday);
    txnQuickBar->addWidget(btnThisWeek);
    txnQuickBar->addWidget(btnLastWeek);
    txnQuickBar->addWidget(btnLast2Weeks);
    txnQuickBar->addWidget(btnThisMonth);
    txnQuickBar->addWidget(btnLastMonth);
    txnQuickBar->addWidget(btnThisYear);
    txnQuickBar->addStretch();
    l1->addLayout(txnQuickBar);

    auto *txnFilterBar = new QHBoxLayout;
    auto *txnFromDate = new QDateEdit(QDate(curYr, 1, 1));
    txnFromDate->setCalendarPopup(true);
    auto *txnToDate = new QDateEdit(QDate(curYr, 12, 31));
    txnToDate->setCalendarPopup(true);

    auto *txnFilterPlat = new QComboBox;
    txnFilterPlat->addItems({"ALL", "AMAZON", "EBAY", "WALMART"});

    auto *txnFilterType = new QComboBox;
    txnFilterType->addItems({"ALL", "SALE", "REFUND", "REFERRAL_FEE", "FBA_FEE",
                             "OTHER_FEE", "SHIPPING_LABEL", "AD_SPEND", "CHARGEBACK", "PAYOUT"});

    auto *txnSettlement = new QComboBox;
    txnSettlement->setMinimumWidth(220);
    txnSettlement->addItem("All Settlements", "");
    auto *btnReloadSettle = new QPushButton("↻");
    btnReloadSettle->setFixedWidth(28);
    btnReloadSettle->setToolTip("Reload settlement list");

    auto *txnSearch = new QLineEdit;
    txnSearch->setPlaceholderText("SKU, order #, or description...");
    txnSearch->setClearButtonEnabled(true);

    auto *btnTxnFilter = new QPushButton("Filter");
    auto *btnTxnReset = new QPushButton("Reset");

    txnFilterBar->addWidget(new QLabel("From:"));
    txnFilterBar->addWidget(txnFromDate);
    txnFilterBar->addWidget(new QLabel("To:"));
    txnFilterBar->addWidget(txnToDate);
    txnFilterBar->addWidget(new QLabel("Platform:"));
    txnFilterBar->addWidget(txnFilterPlat);
    txnFilterBar->addWidget(new QLabel("Type:"));
    txnFilterBar->addWidget(txnFilterType);
    txnFilterBar->addWidget(new QLabel("Settlement:"));
    txnFilterBar->addWidget(txnSettlement);
    txnFilterBar->addWidget(btnReloadSettle);
    txnFilterBar->addWidget(txnSearch, 1);
    txnFilterBar->addWidget(btnTxnFilter);
    txnFilterBar->addWidget(btnTxnReset);
    l1->addLayout(txnFilterBar);

    m_txnProxy = new QSortFilterProxyModel(this);
    m_txnProxy->setSourceModel(m_txnModel);
    m_txnProxy->setFilterKeyColumn(-1);
    m_txnProxy->setFilterCaseSensitivity(Qt::CaseInsensitive);

    auto loadTxnSettlements = [this, txnFilterPlat, txnSettlement]() {
        if (!m_db.isConnected()) return;
        const QString prev = txnSettlement->currentData().toString();
        const QString selPlat = txnFilterPlat->currentText();
        QString platClause;
        if (selPlat != "ALL") {
            platClause = QString(" AND platform = '%1' ").arg(selPlat);
        }

        txnSettlement->blockSignals(true);
        txnSettlement->clear();
        txnSettlement->addItem("All Settlements", "");

        QSqlQuery q(m_db.database());
        const QString sql = QString(
                                "SELECT settlement_id, "
                                "       MIN(platform) AS plat, "
                                "       MAX(DATE(COALESCE(release_date, posted_at))) AS d_rel "
                                "FROM transactions "
                                "WHERE settlement_id IS NOT NULL AND TRIM(settlement_id) <> '' %1 "
                                "GROUP BY settlement_id "
                                "ORDER BY MAX(COALESCE(release_date, posted_at)) DESC, settlement_id DESC")
                                .arg(platClause);
        if (q.exec(sql)) {
            while (q.next()) {
                const QString sid = q.value(0).toString().trimmed();
                const QString plat = q.value(1).toString().trimmed();
                const QDate dRel = q.value(2).toDate();
                const QString label = dRel.isValid()
                                          ? QString("%1 (%2 | Payout %3)").arg(sid, plat, dRel.toString("MM/dd/yy"))
                                          : sid;
                txnSettlement->addItem(label, sid);
            }
        }
        q.finish();

        int idx = txnSettlement->findData(prev);
        txnSettlement->setCurrentIndex(idx >= 0 ? idx : 0);
        txnSettlement->blockSignals(false);
    };

    auto runTxnFilter = [this, txnFromDate, txnToDate, txnFilterPlat, txnFilterType,
                         txnSettlement, loadTxnSettlements, txnSearch]() {
        if (!m_db.isConnected()) return;
        if (txnSettlement->count() <= 1) loadTxnSettlements();

        QStringList where;
        const QString selSettle = txnSettlement->currentData().toString().trimmed();
        if (!selSettle.isEmpty()) {
            QString settleEsc = selSettle;
            settleEsc.replace("'", "''");
            where << QString("settlement_id = '%1'").arg(settleEsc);
        } else {
            where << QString("posted_at BETWEEN '%1 00:00:00' AND '%2 23:59:59'")
            .arg(txnFromDate->date().toString("yyyy-MM-dd"),
                 txnToDate->date().toString("yyyy-MM-dd"));
        }

        if (txnFilterPlat->currentText() != "ALL") {
            where << QString("platform = '%1'").arg(txnFilterPlat->currentText());
        }
        if (txnFilterType->currentText() != "ALL") {
            where << QString("txn_type = '%1'").arg(txnFilterType->currentText());
        }
        QString term = txnSearch->text().trimmed();
        if (!term.isEmpty()) {
            term.replace("'", "''");
            where << QString("(COALESCE(platform_sku,'') LIKE '%%1%' "
                             "OR COALESCE(external_order_id,'') LIKE '%%1%' "
                             "OR COALESCE(description,'') LIKE '%%1%')")
                         .arg(term);
        }

        const QString sql = QString(
                                "SELECT "
                                "  txn_id AS 'Txn ID', "
                                "  posted_at AS 'Date', "
                                "  platform AS 'Platform', "
                                "  txn_type AS 'Type', "
                                "  amount AS 'Amount', "
                                "  external_txn_id AS 'Ref ID', "
                                "  description AS 'Description', "
                                "  external_order_id AS 'Order #', "
                                "  platform_sku AS 'SKU', "
                                "  quantity AS 'Qty', "
                                "  fulfillment AS 'Fulfill', "
                                "  product_sales AS 'Product Sales', "
                                "  shipping_credits AS 'Ship Credits', "
                                "  selling_fees AS 'Selling Fees', "
                                "  fba_fees AS 'FBA Fees', "
                                "  other_fees AS 'Other Fees', "
                                "  sales_tax AS 'Tax (Ref)', "
                                "  txn_status AS 'Status', "
                                "  release_date AS 'Release Date', "
                                "  settlement_id AS 'Settlement ID', "
                                "  ship_state AS 'State' "
                                "FROM transactions "
                                "WHERE %1 "
                                "ORDER BY posted_at DESC, txn_id DESC")
                                .arg(where.join(" AND "));

        m_txnModel->setQuery(sql, m_db.database());
        if (!selSettle.isEmpty() || !term.isEmpty()) {
            while (m_txnModel->canFetchMore()) m_txnModel->fetchMore();
        }

        m_txnTable->setColumnHidden(0, true);  // Txn ID
        m_txnTable->setColumnHidden(5, true);  // Ref ID
        m_txnTable->setColumnHidden(16, true); // Tax (Ref)
        m_txnTable->setColumnHidden(17, true); // Status
        m_txnTable->setColumnHidden(18, true); // Release Date
        m_txnTable->setColumnHidden(19, true); // Settlement ID
        m_txnTable->setColumnHidden(20, true); // State
    };

    auto applyTxnRange = [txnFromDate, txnToDate, txnSettlement, runTxnFilter](const QDate &from, const QDate &to) {
        txnSettlement->blockSignals(true);
        txnSettlement->setCurrentIndex(0);
        txnSettlement->blockSignals(false);
        txnFromDate->setDate(from);
        txnToDate->setDate(to);
        runTxnFilter();
    };

    auto snapTxnPeriod = [applyTxnRange](const QString &period, const QDate &anchor) {
        if (period == "Year") {
            applyTxnRange(QDate(anchor.year(), 1, 1), QDate(anchor.year(), 12, 31));
        } else if (period == "Month") {
            QDate s(anchor.year(), anchor.month(), 1);
            applyTxnRange(s, QDate(anchor.year(), anchor.month(), s.daysInMonth()));
        } else if (period == "Last 2 Weeks") {
            applyTxnRange(anchor.addDays(-13), anchor);
        } else if (period == "Week") {
            QDate mon = anchor.addDays(-(anchor.dayOfWeek() - 1));
            applyTxnRange(mon, mon.addDays(6));
        } else if (period == "Day") {
            applyTxnRange(anchor, anchor);
        }
    };

    auto stepTxnPeriod = [txnPeriod, txnFromDate, txnToDate, applyTxnRange](int dir) {
        const QString p = txnPeriod->currentText();
        QDate fDate = txnFromDate->date();
        QDate tDate = txnToDate->date();

        if (p == "Year") {
            QDate ns(fDate.year() + dir, 1, 1);
            applyTxnRange(ns, QDate(ns.year(), 12, 31));
        } else if (p == "Month") {
            QDate ns = QDate(fDate.year(), fDate.month(), 1).addMonths(dir);
            applyTxnRange(ns, QDate(ns.year(), ns.month(), ns.daysInMonth()));
        } else if (p == "Last 2 Weeks") {
            applyTxnRange(fDate.addDays(dir * 14), tDate.addDays(dir * 14));
        } else if (p == "Week") {
            QDate mon = fDate.addDays(-(fDate.dayOfWeek() - 1)).addDays(dir * 7);
            applyTxnRange(mon, mon.addDays(6));
        } else if (p == "Day") {
            QDate nd = fDate.addDays(dir);
            applyTxnRange(nd, nd);
        } else {
            int span = qMax(1, static_cast<int>(fDate.daysTo(tDate)) + 1);
            applyTxnRange(fDate.addDays(dir * span), tDate.addDays(dir * span));
        }
    };

    connect(btnReloadSettle, &QPushButton::clicked, this, loadTxnSettlements);
    connect(txnFilterPlat, &QComboBox::currentTextChanged, this, [loadTxnSettlements, runTxnFilter](const QString &) {
        loadTxnSettlements();
        runTxnFilter();
    });
    connect(txnSettlement, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this, txnFromDate, txnToDate, txnSettlement, runTxnFilter](int) {
                const QString sid = txnSettlement->currentData().toString().trimmed();
                if (!sid.isEmpty() && m_db.isConnected()) {
                    QSqlQuery q(m_db.database());
                    q.prepare("SELECT MIN(DATE(posted_at)), MAX(DATE(posted_at)) "
                              "FROM transactions WHERE settlement_id = :sid");
                    q.bindValue(":sid", sid);
                    if (q.exec() && q.next()) {
                        const QDate dMin = q.value(0).toDate();
                        const QDate dMax = q.value(1).toDate();
                        if (dMin.isValid()) txnFromDate->setDate(dMin);
                        if (dMax.isValid()) txnToDate->setDate(dMax);
                    }
                    q.finish();
                }
                runTxnFilter();
            });

    connect(txnPeriod, &QComboBox::currentTextChanged, this, [snapTxnPeriod](const QString &p) {
        if (p != "Custom") snapTxnPeriod(p, QDate::currentDate());
    });
    connect(btnPrev, &QPushButton::clicked, this, [stepTxnPeriod]() { stepTxnPeriod(-1); });
    connect(btnNext, &QPushButton::clicked, this, [stepTxnPeriod]() { stepTxnPeriod(1); });

    connect(btnToday, &QPushButton::clicked, this, [txnPeriod, applyTxnRange]() {
        const QDate d = QDate::currentDate();
        txnPeriod->blockSignals(true); txnPeriod->setCurrentText("Day"); txnPeriod->blockSignals(false);
        applyTxnRange(d, d);
    });
    connect(btnThisWeek, &QPushButton::clicked, this, [txnPeriod, applyTxnRange]() {
        const QDate d = QDate::currentDate();
        const QDate mon = d.addDays(-(d.dayOfWeek() - 1));
        txnPeriod->blockSignals(true); txnPeriod->setCurrentText("Week"); txnPeriod->blockSignals(false);
        applyTxnRange(mon, mon.addDays(6));
    });
    connect(btnLastWeek, &QPushButton::clicked, this, [txnPeriod, applyTxnRange]() {
        const QDate d = QDate::currentDate();
        const QDate mon = d.addDays(-(d.dayOfWeek() - 1) - 7);
        txnPeriod->blockSignals(true); txnPeriod->setCurrentText("Week"); txnPeriod->blockSignals(false);
        applyTxnRange(mon, mon.addDays(6));
    });
    connect(btnLast2Weeks, &QPushButton::clicked, this, [txnPeriod, applyTxnRange]() {
        const QDate d = QDate::currentDate();
        txnPeriod->blockSignals(true); txnPeriod->setCurrentText("Last 2 Weeks"); txnPeriod->blockSignals(false);
        applyTxnRange(d.addDays(-13), d);
    });
    connect(btnThisMonth, &QPushButton::clicked, this, [txnPeriod, applyTxnRange]() {
        const QDate d = QDate::currentDate();
        const QDate s(d.year(), d.month(), 1);
        txnPeriod->blockSignals(true); txnPeriod->setCurrentText("Month"); txnPeriod->blockSignals(false);
        applyTxnRange(s, QDate(d.year(), d.month(), s.daysInMonth()));
    });
    connect(btnLastMonth, &QPushButton::clicked, this, [txnPeriod, applyTxnRange]() {
        const QDate s = QDate(QDate::currentDate().year(), QDate::currentDate().month(), 1).addMonths(-1);
        txnPeriod->blockSignals(true); txnPeriod->setCurrentText("Month"); txnPeriod->blockSignals(false);
        applyTxnRange(s, QDate(s.year(), s.month(), s.daysInMonth()));
    });
    connect(btnThisYear, &QPushButton::clicked, this, [txnPeriod, applyTxnRange]() {
        const int y = QDate::currentDate().year();
        txnPeriod->blockSignals(true); txnPeriod->setCurrentText("Year"); txnPeriod->blockSignals(false);
        applyTxnRange(QDate(y, 1, 1), QDate(y, 12, 31));
    });

    connect(btnTxnFilter, &QPushButton::clicked, this, runTxnFilter);
    connect(txnSearch, &QLineEdit::returnPressed, this, runTxnFilter);
    connect(txnFilterType, &QComboBox::currentTextChanged, this, runTxnFilter);
    connect(btnTxnReset, &QPushButton::clicked, this,
            [curYr, txnPeriod, txnFromDate, txnToDate, txnFilterPlat, txnFilterType, txnSettlement, txnSearch, loadTxnSettlements, runTxnFilter]() {
                txnPeriod->blockSignals(true); txnPeriod->setCurrentText("Year"); txnPeriod->blockSignals(false);
                txnFromDate->setDate(QDate(curYr, 1, 1));
                txnToDate->setDate(QDate(curYr, 12, 31));
                txnFilterPlat->blockSignals(true); txnFilterPlat->setCurrentIndex(0); txnFilterPlat->blockSignals(false);
                txnFilterType->blockSignals(true); txnFilterType->setCurrentIndex(0); txnFilterType->blockSignals(false);
                txnSettlement->blockSignals(true); txnSettlement->setCurrentIndex(0); txnSettlement->blockSignals(false);
                txnSearch->clear();
                loadTxnSettlements();
                runTxnFilter();
            });

    m_txnTable = UiHelpers::makeTableView(m_txnProxy);
    optimizeTableView(m_txnTable);
    m_txnTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_txnTable, &QTableView::customContextMenuRequested, this, &MainWindow::onTxnContextMenu);
    l1->addWidget(m_txnTable);
    tables->addWidget(g1, 2);

    auto *g2 = new QGroupBox("Recent Expenses (Right-click: Edit / Delete)");
    auto *l2 = new QVBoxLayout(g2);
    m_expenseTable = UiHelpers::makeTableView(m_expenseModel);
    optimizeTableView(m_expenseTable);
    m_expenseTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_expenseTable, &QTableView::customContextMenuRequested, this, &MainWindow::onExpenseContextMenu);
    l2->addWidget(m_expenseTable);
    tables->addWidget(g2, 1);
    layout->addLayout(tables, 1);
    return w;
}




QWidget* MainWindow::buildProfitLossTab() {
    auto *w = new QWidget;
    auto *layout = new QVBoxLayout(w);

    const QDate today = QDate::currentDate();
    const int yr = today.year();

    auto *quickBar = new QHBoxLayout;
    auto *plPeriod = new QComboBox;
    plPeriod->addItems({"Year", "Month", "Last 2 Weeks", "Week", "Day", "Custom"});

    auto *btnPrev = new QPushButton("<");
    btnPrev->setFixedWidth(32);
    btnPrev->setToolTip("Previous period");
    auto *btnNext = new QPushButton(">");
    btnNext->setFixedWidth(32);
    btnNext->setToolTip("Next period");

    auto *btnToday      = new QPushButton("Today");
    auto *btnThisWeek   = new QPushButton("This Week");
    auto *btnLastWeek   = new QPushButton("Last Week");
    auto *btnLast2Weeks = new QPushButton("Last 2 Weeks");
    auto *btnThisMonth  = new QPushButton("This Month");
    auto *btnLastMonth  = new QPushButton("Last Month");
    auto *btnThisYear   = new QPushButton("This Year");

    quickBar->addWidget(new QLabel("Period:"));
    quickBar->addWidget(plPeriod);
    quickBar->addWidget(btnPrev);
    quickBar->addWidget(btnNext);
    quickBar->addSpacing(10);
    quickBar->addWidget(btnToday);
    quickBar->addWidget(btnThisWeek);
    quickBar->addWidget(btnLastWeek);
    quickBar->addWidget(btnLast2Weeks);
    quickBar->addWidget(btnThisMonth);
    quickBar->addWidget(btnLastMonth);
    quickBar->addWidget(btnThisYear);
    quickBar->addStretch();
    layout->addLayout(quickBar);

    auto *bar = new QHBoxLayout;
    m_plFromDate = new QDateEdit(QDate(yr, 1, 1));
    m_plFromDate->setCalendarPopup(true);
    m_plToDate = new QDateEdit(QDate(yr, 12, 31));
    m_plToDate->setCalendarPopup(true);

    auto *plPlatform = new QComboBox;
    plPlatform->addItems({"ALL", "AMAZON", "WALMART", "EBAY"});

    m_plGroupBy = new QComboBox;
    m_plGroupBy->addItems({"Statement + Profit", "By Platform", "Profit per SKU"});

    auto *plSettlement = new QComboBox;
    plSettlement->setMinimumWidth(260);
    plSettlement->addItem("All Settlements", "");
    auto *btnReloadSettle = new QPushButton("↻");
    btnReloadSettle->setFixedWidth(28);
    btnReloadSettle->setToolTip("Reload settlement list");

    m_plSkuFilter = new QLineEdit;
    m_plSkuFilter->setPlaceholderText("Search SKU or item name...");
    m_plSkuFilter->setClearButtonEnabled(true);
    m_plSkuFilter->setMaximumWidth(200);

    auto *btnApply = new QPushButton("Apply Filter");

    bar->addWidget(new QLabel("From:"));
    bar->addWidget(m_plFromDate);
    bar->addWidget(new QLabel("To:"));
    bar->addWidget(m_plToDate);
    bar->addWidget(new QLabel("Platform:"));
    bar->addWidget(plPlatform);
    bar->addWidget(new QLabel("View:"));
    bar->addWidget(m_plGroupBy);
    bar->addWidget(new QLabel("Settlement:"));
    bar->addWidget(plSettlement);
    bar->addWidget(btnReloadSettle);
    bar->addWidget(new QLabel("Search:"));
    bar->addWidget(m_plSkuFilter);
    bar->addWidget(btnApply);
    bar->addStretch();
    layout->addLayout(bar);

    auto makeStmtCard = [](const QString &title, QLabel *&valLbl, const QString &colorHex) -> QGroupBox* {
        auto *box = new QGroupBox(title);
        auto *vl = new QVBoxLayout(box);
        vl->setContentsMargins(10, 6, 10, 6);
        valLbl = new QLabel("$0.00");
        QFont cf = valLbl->font();
        cf.setPointSize(14);
        cf.setBold(true);
        valLbl->setFont(cf);
        valLbl->setStyleSheet(QString("color: %1;").arg(colorHex));
        vl->addWidget(valLbl);
        return box;
    };

    QLabel *lblStmtNet = nullptr;
    QLabel *lblStmtSales = nullptr;
    QLabel *lblStmtRefunds = nullptr;
    QLabel *lblStmtExpenses = nullptr;
    QLabel *lblStmtExternal = nullptr;
    QLabel *lblStmtProfit = nullptr;

    auto *cardsRow = new QHBoxLayout;
    cardsRow->addWidget(makeStmtCard("Sales", lblStmtSales, "#0a7e8c"));
    cardsRow->addWidget(makeStmtCard("Refunds", lblStmtRefunds, "#b02a37"));
    cardsRow->addWidget(makeStmtCard("Platform Fees", lblStmtExpenses, "#b02a37"));
    cardsRow->addWidget(makeStmtCard("External (Sup+Veeqo+COGS)", lblStmtExternal, "#856404"));
    cardsRow->addWidget(makeStmtCard("Total Net Profit", lblStmtProfit, "#0d6efd"));
    cardsRow->addWidget(makeStmtCard("Payout (Info Only)", lblStmtNet, "#0a3622"));
    layout->addLayout(cardsRow);

    m_lblPlNetSummary = new QLabel("Net Profit Summary");
    QFont f = m_lblPlNetSummary->font();
    f.setPointSize(11);
    f.setBold(true);
    m_lblPlNetSummary->setFont(f);
    layout->addWidget(m_lblPlNetSummary);

    m_plDetailModel = new QSqlQueryModel(this);
    auto *plProxy = new QSortFilterProxyModel(this);
    plProxy->setSourceModel(m_plDetailModel);
    plProxy->setFilterKeyColumn(-1);
    plProxy->setFilterCaseSensitivity(Qt::CaseInsensitive);
    connect(m_plSkuFilter, &QLineEdit::textChanged, this, [this, plProxy](const QString &text) {
        if (m_plGroupBy && m_plGroupBy->currentIndex() == 2) {
            plProxy->setFilterFixedString(text.trimmed());
        } else {
            plProxy->setFilterFixedString(QString());
        }
    });

    m_plTable = UiHelpers::makeTableView(plProxy);
    m_plTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    layout->addWidget(m_plTable, 1);

    auto loadSettlements = [this, plPlatform, plSettlement]() {
        if (!m_db.isConnected()) return;
        const QString prev = plSettlement->currentData().toString();
        const QString selPlat = plPlatform->currentText();
        QString platClause;
        if (selPlat != "ALL") {
            platClause = QString(" AND platform = '%1' ").arg(selPlat);
        }

        plSettlement->blockSignals(true);
        plSettlement->clear();
        plSettlement->addItem("All Settlements", "");

        QSqlQuery q(m_db.database());
        const QString sql = QString(
                                "SELECT settlement_id, "
                                "       MIN(platform) AS plat, "
                                "       MIN(DATE(posted_at)) AS d_min, "
                                "       MAX(DATE(COALESCE(release_date, posted_at))) AS d_rel "
                                "FROM transactions "
                                "WHERE settlement_id IS NOT NULL AND TRIM(settlement_id) <> '' %1 "
                                "GROUP BY settlement_id "
                                "ORDER BY MAX(COALESCE(release_date, posted_at)) DESC, settlement_id DESC")
                                .arg(platClause);
        if (q.exec(sql)) {
            while (q.next()) {
                const QString sid = q.value(0).toString().trimmed();
                const QString plat = q.value(1).toString().trimmed();
                const QDate dMin = q.value(2).toDate();
                const QDate dRel = q.value(3).toDate();
                QString label = sid;
                if (dMin.isValid() && dRel.isValid()) {
                    label = QString("%1 (%2 | Payout %3)")
                    .arg(sid, plat, dRel.toString("MM/dd/yy"));
                }
                plSettlement->addItem(label, sid);
            }
        }
        q.finish();

        int idx = plSettlement->findData(prev);
        plSettlement->setCurrentIndex(idx >= 0 ? idx : 0);
        plSettlement->blockSignals(false);
    };

    auto runPlQuery = [this, plPlatform, plSettlement, loadSettlements,
                       lblStmtNet, lblStmtSales, lblStmtRefunds,
                       lblStmtExpenses, lblStmtExternal, lblStmtProfit]() {
        if (!m_db.isConnected()) return;
        if (plSettlement->count() <= 1) loadSettlements();

        const QString selPlat = plPlatform->currentText();
        const QString wherePlat = (selPlat == "ALL")
                                      ? QString()
                                      : QString(" AND t.platform = '%1' ").arg(selPlat);

        const QString selSettle = plSettlement->currentData().toString().trimmed();
        QString settleEsc = selSettle;
        settleEsc.replace("'", "''");

        QString fromDt = m_plFromDate->date().toString("yyyy-MM-dd") + " 00:00:00";
        QString toDt = m_plToDate->date().toString("yyyy-MM-dd") + " 23:59:59";
        QString whereDateOrSettle = selSettle.isEmpty()
                                        ? QString("t.posted_at BETWEEN '%1' AND '%2'").arg(fromDt, toDt)
                                        : QString("t.settlement_id = '%1'").arg(settleEsc);

        QString skuLike = m_plSkuFilter->text().trimmed();
        QString escaped = skuLike;
        escaped.replace("'", "''");
        QString whereSku;
        if (!skuLike.isEmpty() && m_plGroupBy->currentIndex() != 2) {
            whereSku = QString(
                           " AND (COALESCE(t.platform_sku, '') LIKE '%%1%' "
                           "      OR t.platform_sku IN ( "
                           "          SELECT sku_code FROM internal_skus WHERE title LIKE '%%1%' "
                           "          UNION "
                           "          SELECT ml.platform_sku FROM marketplace_listings ml "
                           "          LEFT JOIN listing_bundle_items bi ON bi.listing_id = ml.listing_id "
                           "          LEFT JOIN internal_skus s ON s.sku_id = bi.sku_id "
                           "          WHERE ml.listing_title LIKE '%%1%' OR s.title LIKE '%%1%' "
                           "      )) ").arg(escaped);
        }

        const QString supplyWhere = selSettle.isEmpty()
                                        ? QString("t.posted_at BETWEEN '%1' AND '%2' %3 %4 "
                                                  "AND (t.external_txn_id LIKE 'AMZ_SUP_%' "
                                                  "OR t.external_txn_id LIKE 'WM_SUP_%' "
                                                  "OR t.external_txn_id LIKE 'EBAY_SUP_%')")
                                              .arg(fromDt, toDt, wherePlat, whereSku)
                                        : QString("t.settlement_id = '%1' %2 %3 "
                                                  "AND (t.external_txn_id LIKE 'AMZ_SUP_%' "
                                                  "OR t.external_txn_id LIKE 'WM_SUP_%' "
                                                  "OR t.external_txn_id LIKE 'EBAY_SUP_%')")
                                              .arg(settleEsc, wherePlat, whereSku);


        const QString veeqoWhere = selSettle.isEmpty()
                                       ? QString("t.posted_at BETWEEN '%1' AND '%2' %3 %4 AND t.external_txn_id LIKE 'VEEQO_%'")
                                             .arg(fromDt, toDt, wherePlat, whereSku)
                                       : QString("t.external_txn_id LIKE 'VEEQO_%' %2 AND t.external_order_id IN ("
                                                 "SELECT DISTINCT s.external_order_id FROM transactions s "
                                                 "WHERE s.settlement_id = '%1' AND s.txn_type = 'SALE' AND s.external_order_id IS NOT NULL)")
                                             .arg(settleEsc, wherePlat);

        QString cogsPlatClause;
        if (selPlat != "ALL") {
            cogsPlatClause = QString(" AND (CASE WHEN m.note LIKE 'WM%' OR m.note LIKE 'WALMART%' THEN 'WALMART' "
                                     "           WHEN m.note LIKE 'EBAY%' THEN 'EBAY' "
                                     "           ELSE 'AMAZON' END) = '%1' ").arg(selPlat);
        }

        const QString cogsWhere = selSettle.isEmpty()
                                      ? QString("m.created_at BETWEEN '%1' AND '%2' %3").arg(fromDt, toDt, cogsPlatClause)
                                      : QString("EXISTS (SELECT 1 FROM transactions s "
                                                "WHERE s.settlement_id = '%1' AND s.txn_type = 'SALE' "
                                                "AND s.external_order_id IS NOT NULL AND TRIM(s.external_order_id) <> '' "
                                                "AND m.note LIKE CONCAT('%', s.external_order_id, '%')) %2")
                                            .arg(settleEsc, cogsPlatClause);

        double sSales = 0.0, sRef = 0.0, sExp = 0.0, sNet = 0.0;
        double sSupply = 0.0, sVeeqo = 0.0, sCogs = 0.0;
        {
            QSqlQuery qSum(m_db.database());
            const QString sumSql = QString(
                                       "SELECT "
                                       "  ROUND(COALESCE(SUM(CASE WHEN t.txn_type='SALE' THEN (t.product_sales + t.shipping_credits) ELSE 0 END),0), 2), "
                                       "  ROUND(COALESCE(SUM(CASE WHEN t.txn_type='REFUND' THEN t.amount ELSE 0 END),0), 2), "
                                       "  ROUND(COALESCE(SUM(CASE WHEN t.txn_type='SALE' THEN (t.selling_fees + t.fba_fees + t.other_fees) "
                                       "                          WHEN t.txn_type IN ('REFERRAL_FEE','FBA_FEE','OTHER_FEE','SHIPPING_LABEL','AD_SPEND','CHARGEBACK') "
                                       "                               THEN t.amount ELSE 0 END),0), 2), "
                                       "  ROUND(COALESCE(SUM(CASE WHEN t.txn_type NOT IN ('TAX_COLLECTED','TAX_REMITTED','PAYOUT','COGS') "
                                       "                          THEN t.amount ELSE 0 END),0), 2) "
                                       "FROM transactions t "
                                       "WHERE %1 %2 %3 "
                                       "  AND COALESCE(t.external_txn_id,'') NOT LIKE 'AMZ_SUP_%' "
                                       "  AND COALESCE(t.external_txn_id,'') NOT LIKE 'WM_SUP_%' "
                                       "  AND COALESCE(t.external_txn_id,'') NOT LIKE 'VEEQO_%'")
                                       .arg(whereDateOrSettle, wherePlat, whereSku);
            if (qSum.exec(sumSql) && qSum.next()) {
                sSales = qSum.value(0).toDouble();
                sRef   = qSum.value(1).toDouble();
                sExp   = qSum.value(2).toDouble();
                sNet   = qSum.value(3).toDouble();
            }
            qSum.finish();

            if (qSum.exec(QString("SELECT ROUND(COALESCE(SUM(t.amount),0), 2) FROM transactions t WHERE %1").arg(supplyWhere)) && qSum.next())
                sSupply = qSum.value(0).toDouble();
            qSum.finish();

            if (qSum.exec(QString("SELECT ROUND(COALESCE(SUM(t.amount),0), 2) FROM transactions t WHERE %1").arg(veeqoWhere)) && qSum.next())
                sVeeqo = qSum.value(0).toDouble();
            qSum.finish();

            if (qSum.exec(QString("SELECT ROUND(COALESCE(SUM(CASE WHEN m.movement_type='SALE' AND m.lot_id IS NOT NULL "
                                  "THEN (-m.qty_delta)*COALESCE(m.unit_cost,0) ELSE 0 END),0), 2) "
                                  "FROM inventory_movements m WHERE %1").arg(cogsWhere)) && qSum.next())
                sCogs = qSum.value(0).toDouble();
            qSum.finish();
        }

        const double sExternal = sSupply + sVeeqo - sCogs;
        const double sTotalProfit = sNet + sExternal;

        lblStmtSales->setText(QString("$%1").arg(sSales, 0, 'f', 2));
        lblStmtRefunds->setText(QString("$%1").arg(sRef, 0, 'f', 2));
        lblStmtExpenses->setText(QString("$%1").arg(sExp, 0, 'f', 2));
        lblStmtExternal->setText(QString("$%1").arg(sExternal, 0, 'f', 2));
        lblStmtProfit->setText(QString("$%1").arg(sTotalProfit, 0, 'f', 2));
        lblStmtNet->setText(QString("$%1").arg(sNet, 0, 'f', 2));

        const int viewIdx = m_plGroupBy->currentIndex();
        if (viewIdx == 0) {
            const QString stmtWhere = QString(
                                          "%1 %2 %3 "
                                          "AND COALESCE(t.external_txn_id,'') NOT LIKE 'AMZ_SUP_%' "
                                          "AND COALESCE(t.external_txn_id,'') NOT LIKE 'WM_SUP_%' "
                                          "AND COALESCE(t.external_txn_id,'') NOT LIKE 'VEEQO_%' "
                                          "AND t.txn_type NOT IN ('TAX_COLLECTED','TAX_REMITTED','PAYOUT','COGS')")
                                          .arg(whereDateOrSettle, wherePlat, whereSku);

            m_plDetailModel->setQuery(QString(
                                          "SELECT '1. Sales' AS 'Category', 'Product charges' AS 'Line Item', "
                                          "       ROUND(COALESCE(SUM(CASE WHEN t.txn_type='SALE' THEN t.product_sales ELSE 0 END),0), 2) AS 'Amount' "
                                          "FROM transactions t WHERE %1 "
                                          "UNION ALL "
                                          "SELECT '1. Sales', 'Shipping credits', "
                                          "       ROUND(COALESCE(SUM(CASE WHEN t.txn_type='SALE' THEN t.shipping_credits ELSE 0 END),0), 2) "
                                          "FROM transactions t WHERE %1 "
                                          "UNION ALL "
                                          "SELECT '2. Refunds', 'Refunds (net)', "
                                          "       ROUND(COALESCE(SUM(CASE WHEN t.txn_type='REFUND' THEN t.amount ELSE 0 END),0), 2) "
                                          "FROM transactions t WHERE %1 "
                                          "UNION ALL "
                                          "SELECT '3. Platform Fees', 'FBA fees', "
                                          "       ROUND(COALESCE(SUM(CASE WHEN t.txn_type='FBA_FEE' THEN t.amount "
                                          "                               WHEN t.txn_type='SALE' THEN t.fba_fees ELSE 0 END),0), 2) "
                                          "FROM transactions t WHERE %1 "
                                          "UNION ALL "
                                          "SELECT '3. Platform Fees', 'Shipping charges (Platform)', "
                                          "       ROUND(COALESCE(SUM(CASE WHEN t.txn_type='SHIPPING_LABEL' THEN t.amount ELSE 0 END),0), 2) "
                                          "FROM transactions t WHERE %1 "
                                          "UNION ALL "
                                          "SELECT '3. Platform Fees', 'Referral fees', "
                                          "       ROUND(COALESCE(SUM(CASE WHEN t.txn_type='REFERRAL_FEE' THEN t.amount "
                                          "                               WHEN t.txn_type='SALE' THEN t.selling_fees ELSE 0 END),0), 2) "
                                          "FROM transactions t WHERE %1 "
                                          "UNION ALL "
                                          "SELECT '3. Platform Fees', 'Other / Ads / Chargebacks', "
                                          "       ROUND(COALESCE(SUM(CASE WHEN t.txn_type IN ('OTHER_FEE','AD_SPEND','CHARGEBACK') THEN t.amount "
                                          "                               WHEN t.txn_type='SALE' THEN t.other_fees ELSE 0 END),0), 2) "
                                          "FROM transactions t WHERE %1 "
                                          "UNION ALL "
                                          "SELECT '4. External Costs', 'Packaging supply (AMZ_SUP_ / WM_SUP_)', "
                                          "       ROUND(%2, 2) "
                                          "UNION ALL "
                                          "SELECT '4. External Costs', 'Veeqo shipping labels', "
                                          "       ROUND(%3, 2) "
                                          "UNION ALL "
                                          "SELECT '4. External Costs', 'COGS (FIFO inventory cost)', "
                                          "       ROUND(%4, 2) "
                                          "UNION ALL "
                                          "SELECT '5. Profit', 'TOTAL NET PROFIT', "
                                          "       ROUND(%5, 2) "
                                          "UNION ALL "
                                          "SELECT '6. Reference', 'Platform Payout / Net Proceeds (info only)', "
                                          "       ROUND(%6, 2)")
                                          .arg(stmtWhere)
                                          .arg(sSupply, 0, 'f', 2)
                                          .arg(sVeeqo, 0, 'f', 2)
                                          .arg(-sCogs, 0, 'f', 2)
                                          .arg(sTotalProfit, 0, 'f', 2)
                                          .arg(sNet, 0, 'f', 2), m_db.database());

            m_plTable->sortByColumn(0, Qt::AscendingOrder);
        } else if (viewIdx == 1) {
            m_plDetailModel->setQuery(QString(
                                          "SELECT "
                                          "  tx.platform AS 'Platform', "
                                          "  tx.gross_sales AS 'Gross Sales', "
                                          "  tx.refunds AS 'Refunds', "
                                          "  tx.ref_fees AS 'Referral Fees', "
                                          "  tx.fba_fees AS 'FBA Fees', "
                                          "  tx.other_fees AS 'Other/Supply Fees', "
                                          "  tx.ship_fees AS 'Shipping', "
                                          "  tx.ads AS 'Ads', "
                                          "  tx.chargebacks AS 'Chargebacks', "
                                          "  tx.net_before_cogs AS 'Net Before COGS', "
                                          "  COALESCE(cg.cogs, 0.00) AS 'COGS', "
                                          "  ROUND(tx.net_before_cogs - COALESCE(cg.cogs, 0.00), 2) AS 'Net Profit' "
                                          "FROM ( "
                                          "  SELECT "
                                          "    t.platform, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='SALE' THEN (t.product_sales + t.shipping_credits) ELSE 0 END), 2) AS gross_sales, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='REFUND' THEN t.amount ELSE 0 END), 2) AS refunds, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='REFERRAL_FEE' THEN t.amount "
                                          "                   WHEN t.txn_type='SALE' THEN t.selling_fees ELSE 0 END), 2) AS ref_fees, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='FBA_FEE' THEN t.amount "
                                          "                   WHEN t.txn_type='SALE' THEN t.fba_fees ELSE 0 END), 2) AS fba_fees, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='OTHER_FEE' THEN t.amount "
                                          "                   WHEN t.txn_type='SALE' THEN t.other_fees ELSE 0 END), 2) AS other_fees, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='SHIPPING_LABEL' THEN t.amount ELSE 0 END), 2) AS ship_fees, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='AD_SPEND' THEN t.amount ELSE 0 END), 2) AS ads, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='CHARGEBACK' THEN t.amount ELSE 0 END), 2) AS chargebacks, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type NOT IN ('TAX_COLLECTED','TAX_REMITTED','PAYOUT','COGS') THEN t.amount ELSE 0 END), 2) AS net_before_cogs "
                                          "  FROM transactions t "
                                          "  WHERE %1 %2 %3 "
                                          "  GROUP BY t.platform "
                                          ") tx "
                                          "LEFT JOIN ( "
                                          "  SELECT CASE "
                                          "           WHEN m.note LIKE 'WM%' OR m.note LIKE 'WALMART%' THEN 'WALMART' "
                                          "           WHEN m.note LIKE 'EBAY%' THEN 'EBAY' "
                                          "           ELSE 'AMAZON' "
                                          "         END AS platform, "
                                          "         ROUND(SUM(CASE WHEN m.movement_type='SALE' AND m.lot_id IS NOT NULL "
                                          "                   THEN (-m.qty_delta)*COALESCE(m.unit_cost,0) ELSE 0 END), 2) AS cogs "
                                          "  FROM inventory_movements m "
                                          "  WHERE %4 "
                                          "  GROUP BY platform "
                                          ") cg ON cg.platform = tx.platform "
                                          "ORDER BY tx.platform")
                                          .arg(whereDateOrSettle, wherePlat, whereSku, cogsWhere), m_db.database());
        } else {
            m_plDetailModel->setQuery(QString(
                                          "SELECT "
                                          "  tx.platform AS 'Platform', "
                                          "  tx.sku AS 'SKU', "
                                          "  COALESCE(d.item_desc, '') AS 'Item Description', "
                                          "  tx.units AS 'Units Sold', "
                                          "  tx.sales AS 'Gross Sales', "
                                          "  tx.refunds AS 'Refunds', "
                                          "  tx.ref_fees AS 'Referral Fees', "
                                          "  tx.fba_fees AS 'FBA Fees', "
                                          "  tx.other_fees AS 'Other/Supply Fees', "
                                          "  tx.ship_fees AS 'Shipping', "
                                          "  COALESCE(cg.cogs, 0.00) AS 'COGS', "
                                          "  ROUND(tx.net_before_cogs - COALESCE(cg.cogs, 0.00), 2) AS 'Net Profit', "
                                          "  ROUND((tx.net_before_cogs - COALESCE(cg.cogs, 0.00)) / NULLIF(tx.units, 0), 2) AS 'Profit/Unit', "
                                          "  ROUND(((tx.net_before_cogs - COALESCE(cg.cogs, 0.00)) / NULLIF(COALESCE(cg.cogs, 0.00), 0)) * 100, 1) AS 'ROI %' "
                                          "FROM ( "
                                          "  SELECT "
                                          "    t.platform, "
                                          "    COALESCE(NULLIF(t.platform_sku, ''), '(Unassigned)') AS sku, "
                                          "    SUM(CASE WHEN t.txn_type='SALE' THEN t.quantity ELSE 0 END) AS units, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='SALE' THEN (t.product_sales + t.shipping_credits) ELSE 0 END), 2) AS sales, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='REFUND' THEN t.amount ELSE 0 END), 2) AS refunds, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='REFERRAL_FEE' THEN t.amount "
                                          "                   WHEN t.txn_type='SALE' THEN t.selling_fees ELSE 0 END), 2) AS ref_fees, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='FBA_FEE' THEN t.amount "
                                          "                   WHEN t.txn_type='SALE' THEN t.fba_fees ELSE 0 END), 2) AS fba_fees, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='OTHER_FEE' THEN t.amount "
                                          "                   WHEN t.txn_type='SALE' THEN t.other_fees ELSE 0 END), 2) AS other_fees, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type='SHIPPING_LABEL' THEN t.amount ELSE 0 END), 2) AS ship_fees, "
                                          "    ROUND(SUM(CASE WHEN t.txn_type NOT IN ('TAX_COLLECTED','TAX_REMITTED','PAYOUT','COGS') THEN t.amount ELSE 0 END), 2) AS net_before_cogs "
                                          "  FROM transactions t "
                                          "  WHERE %1 %2 %3 "
                                          "  GROUP BY t.platform, COALESCE(NULLIF(t.platform_sku, ''), '(Unassigned)') "
                                          ") tx "
                                          "LEFT JOIN ( "
                                          "  SELECT x.match_plat, x.match_sku, ROUND(SUM(x.row_cogs), 2) AS cogs "
                                          "  FROM ( "
                                          "    SELECT "
                                          "      CASE WHEN m.note LIKE 'WM%' OR m.note LIKE 'WALMART%' THEN 'WALMART' "
                                          "           WHEN m.note LIKE 'EBAY%' THEN 'EBAY' "
                                          "           ELSE 'AMAZON' END AS match_plat, "
                                          "      COALESCE( "
                                          "        (SELECT t2.platform_sku "
                                          "         FROM transactions t2 "
                                          "         WHERE t2.txn_type = 'SALE' "
                                          "           AND t2.external_order_id IS NOT NULL "
                                          "           AND TRIM(t2.external_order_id) <> '' "
                                          "           AND m.note LIKE CONCAT('%', t2.external_order_id, '%') "
                                          "         LIMIT 1), "
                                          "        s.sku_code "
                                          "      ) AS match_sku, "
                                          "      CASE WHEN m.movement_type='SALE' AND m.lot_id IS NOT NULL "
                                          "           THEN (-m.qty_delta)*COALESCE(m.unit_cost,0) ELSE 0 END AS row_cogs "
                                          "    FROM inventory_movements m "
                                          "    JOIN internal_skus s ON s.sku_id = m.sku_id "
                                          "    WHERE %4 "
                                          "  ) x "
                                          "  GROUP BY x.match_plat, x.match_sku "
                                          ") cg ON cg.match_plat = tx.platform AND cg.match_sku = tx.sku "
                                          "LEFT JOIN ( "
                                          "  SELECT sku_key, MAX(title) AS item_desc "
                                          "  FROM ( "
                                          "    SELECT sku_code AS sku_key, NULLIF(TRIM(title), '') AS title "
                                          "    FROM internal_skus "
                                          "    UNION ALL "
                                          "    SELECT ml.platform_sku AS sku_key, "
                                          "           COALESCE(NULLIF(TRIM(s.title), ''), NULLIF(TRIM(ml.listing_title), '')) AS title "
                                          "    FROM marketplace_listings ml "
                                          "    LEFT JOIN listing_bundle_items bi ON bi.listing_id = ml.listing_id "
                                          "    LEFT JOIN internal_skus s ON s.sku_id = bi.sku_id "
                                          "  ) u "
                                          "  GROUP BY sku_key "
                                          ") d ON d.sku_key = tx.sku "
                                          "ORDER BY tx.platform, `Net Profit` DESC")
                                          .arg(whereDateOrSettle, wherePlat, whereSku, cogsWhere), m_db.database());
        }
        m_plTable->resizeColumnsToContents();
    };

    auto applyRange = [this, plSettlement, runPlQuery](const QDate &from, const QDate &to) {
        plSettlement->blockSignals(true);
        plSettlement->setCurrentIndex(0);
        plSettlement->blockSignals(false);
        m_plFromDate->setDate(from);
        m_plToDate->setDate(to);
        runPlQuery();
    };

    auto snapToPeriod = [applyRange](const QString &period, const QDate &anchor) {
        if (period == "Year") {
            applyRange(QDate(anchor.year(), 1, 1), QDate(anchor.year(), 12, 31));
        } else if (period == "Month") {
            QDate s(anchor.year(), anchor.month(), 1);
            applyRange(s, QDate(anchor.year(), anchor.month(), s.daysInMonth()));
        } else if (period == "Last 2 Weeks") {
            applyRange(anchor.addDays(-13), anchor);
        } else if (period == "Week") {
            QDate mon = anchor.addDays(-(anchor.dayOfWeek() - 1));
            applyRange(mon, mon.addDays(6));
        } else if (period == "Day") {
            applyRange(anchor, anchor);
        }
    };

    auto stepPeriod = [this, plPeriod, applyRange](int dir) {
        const QString p = plPeriod->currentText();
        QDate fDate = m_plFromDate->date();
        QDate tDate = m_plToDate->date();

        if (p == "Year") {
            QDate ns(fDate.year() + dir, 1, 1);
            applyRange(ns, QDate(ns.year(), 12, 31));
        } else if (p == "Month") {
            QDate ns = QDate(fDate.year(), fDate.month(), 1).addMonths(dir);
            applyRange(ns, QDate(ns.year(), ns.month(), ns.daysInMonth()));
        } else if (p == "Last 2 Weeks") {
            applyRange(fDate.addDays(dir * 14), tDate.addDays(dir * 14));
        } else if (p == "Week") {
            QDate mon = fDate.addDays(-(fDate.dayOfWeek() - 1)).addDays(dir * 7);
            applyRange(mon, mon.addDays(6));
        } else if (p == "Day") {
            QDate nd = fDate.addDays(dir);
            applyRange(nd, nd);
        } else {
            int span = qMax(1, static_cast<int>(fDate.daysTo(tDate)) + 1);
            applyRange(fDate.addDays(dir * span), tDate.addDays(dir * span));
        }
    };

    connect(btnReloadSettle, &QPushButton::clicked, this, loadSettlements);
    connect(plPlatform, &QComboBox::currentTextChanged, this, [loadSettlements, runPlQuery](const QString &) {
        loadSettlements();
        runPlQuery();
    });
    connect(plSettlement, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this, plSettlement, runPlQuery](int) {
                const QString sid = plSettlement->currentData().toString().trimmed();
                if (!sid.isEmpty() && m_db.isConnected()) {
                    QSqlQuery q(m_db.database());
                    q.prepare("SELECT MIN(DATE(posted_at)), MAX(DATE(posted_at)) "
                              "FROM transactions WHERE settlement_id = :sid");
                    q.bindValue(":sid", sid);
                    if (q.exec() && q.next()) {
                        const QDate dMin = q.value(0).toDate();
                        const QDate dMax = q.value(1).toDate();
                        if (dMin.isValid()) m_plFromDate->setDate(dMin);
                        if (dMax.isValid()) m_plToDate->setDate(dMax);
                    }
                    q.finish();
                }
                runPlQuery();
            });

    connect(plPeriod, &QComboBox::currentTextChanged, this, [snapToPeriod](const QString &p) {
        if (p != "Custom") snapToPeriod(p, QDate::currentDate());
    });
    connect(btnPrev, &QPushButton::clicked, this, [stepPeriod]() { stepPeriod(-1); });
    connect(btnNext, &QPushButton::clicked, this, [stepPeriod]() { stepPeriod(1); });

    connect(btnToday, &QPushButton::clicked, this, [plPeriod, applyRange]() {
        const QDate d = QDate::currentDate();
        plPeriod->blockSignals(true); plPeriod->setCurrentText("Day"); plPeriod->blockSignals(false);
        applyRange(d, d);
    });
    connect(btnThisWeek, &QPushButton::clicked, this, [plPeriod, applyRange]() {
        const QDate d = QDate::currentDate();
        const QDate mon = d.addDays(-(d.dayOfWeek() - 1));
        plPeriod->blockSignals(true); plPeriod->setCurrentText("Week"); plPeriod->blockSignals(false);
        applyRange(mon, mon.addDays(6));
    });
    connect(btnLastWeek, &QPushButton::clicked, this, [plPeriod, applyRange]() {
        const QDate d = QDate::currentDate();
        const QDate mon = d.addDays(-(d.dayOfWeek() - 1) - 7);
        plPeriod->blockSignals(true); plPeriod->setCurrentText("Week"); plPeriod->blockSignals(false);
        applyRange(mon, mon.addDays(6));
    });
    connect(btnLast2Weeks, &QPushButton::clicked, this, [plPeriod, applyRange]() {
        const QDate d = QDate::currentDate();
        plPeriod->blockSignals(true); plPeriod->setCurrentText("Last 2 Weeks"); plPeriod->blockSignals(false);
        applyRange(d.addDays(-13), d);
    });
    connect(btnThisMonth, &QPushButton::clicked, this, [plPeriod, applyRange]() {
        const QDate d = QDate::currentDate();
        const QDate s(d.year(), d.month(), 1);
        plPeriod->blockSignals(true); plPeriod->setCurrentText("Month"); plPeriod->blockSignals(false);
        applyRange(s, QDate(d.year(), d.month(), s.daysInMonth()));
    });
    connect(btnLastMonth, &QPushButton::clicked, this, [plPeriod, applyRange]() {
        const QDate s = QDate(QDate::currentDate().year(), QDate::currentDate().month(), 1).addMonths(-1);
        plPeriod->blockSignals(true); plPeriod->setCurrentText("Month"); plPeriod->blockSignals(false);
        applyRange(s, QDate(s.year(), s.month(), s.daysInMonth()));
    });
    connect(btnThisYear, &QPushButton::clicked, this, [plPeriod, applyRange]() {
        const int y = QDate::currentDate().year();
        plPeriod->blockSignals(true); plPeriod->setCurrentText("Year"); plPeriod->blockSignals(false);
        applyRange(QDate(y, 1, 1), QDate(y, 12, 31));
    });

    if (m_plGroupBy->currentIndex() == 2) {
        plProxy->setFilterFixedString(m_plSkuFilter->text().trimmed());
    } else {
        plProxy->setFilterFixedString(QString());
    }

    connect(btnApply, &QPushButton::clicked, this, runPlQuery);
    connect(m_plGroupBy, &QComboBox::currentIndexChanged, this, runPlQuery);
    connect(m_plSkuFilter, &QLineEdit::returnPressed, this, runPlQuery);
    return w;
}





void MainWindow::onImportWalmartCsv() {
    const QString filePath = QFileDialog::getOpenFileName(
        this,
        tr("Import Walmart Reconciliation Report CSV"),
        QString(),
        tr("CSV Files (*.csv);;All Files (*)")
        );
    if (filePath.isEmpty()) return;

    QDialog optsDlg(this);
    optsDlg.setWindowTitle(tr("Walmart Import Options"));
    auto *vbox = new QVBoxLayout(&optsDlg);
    auto *form = new QFormLayout();

    auto *chkSyncInv = new QCheckBox(tr("Sync inventory movements (uncheck when re-importing)"), &optsDlg);
    chkSyncInv->setChecked(false);

    auto *chkAddSupply = new QCheckBox(tr("Auto-add packaging supply OTHER_FEE per distinct non-zero Order"), &optsDlg);
    chkAddSupply->setChecked(true);

    auto *spinSupply = new QDoubleSpinBox(&optsDlg);
    spinSupply->setPrefix("$");
    spinSupply->setRange(0.0, 100.0);
    spinSupply->setDecimals(2);
    spinSupply->setValue(1.50);

    auto *chkPayouts = new QCheckBox(tr("Import PaymentSummary rows as PAYOUT (excluded from P&L)"), &optsDlg);
    chkPayouts->setChecked(true);

    vbox->addWidget(chkSyncInv);
    vbox->addWidget(chkAddSupply);
    form->addRow(tr("Supply charge per order:"), spinSupply);
    vbox->addLayout(form);
    vbox->addWidget(chkPayouts);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &optsDlg);
    connect(btns, &QDialogButtonBox::accepted, &optsDlg, &QDialog::accept);
    connect(btns, &QDialogButtonBox::rejected, &optsDlg, &QDialog::reject);
    vbox->addWidget(btns);

    if (optsDlg.exec() != QDialog::Accepted) return;

    const bool syncInventory = chkSyncInv->isChecked();
    const bool addSupplyFee  = chkAddSupply->isChecked();
    const double supplyAmt   = -std::abs(spinSupply->value());
    const bool importPayouts = chkPayouts->isChecked();

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QMessageBox::critical(this, tr("Import Error"), tr("Could not open CSV file:\n%1").arg(file.errorString()));
        return;
    }

    QTextStream in(&file);
    in.setEncoding(QStringConverter::Utf8);

    // First non-empty line is the header
    QHash<QString, int> col;
    if (!in.atEnd()) {
        const QStringList headers = parseCsvLine(in.readLine());
        for (int i = 0; i < headers.size(); ++i)
            col.insert(headers[i].toLower(), i);
    }
    if (!col.contains("transaction type") || !col.contains("amount type") || !col.contains("customer order #")) {
        QMessageBox::critical(this, tr("Import Error"), tr("Not a valid Walmart Marketplace reconciliation CSV."));
        return;
    }

    auto field = [&](const QStringList &row, const char *name) -> QString {
        const int idx = col.value(QString::fromLatin1(name).toLower(), -1);
        return (idx >= 0 && idx < row.size()) ? row[idx].trimmed() : QString();
    };

    auto parseWmDate = [](const QString &raw) -> QString {
        const QString s = raw.trimmed();
        if (s.isEmpty()) return QString();
        QDate d = QDate::fromString(s, "M/d/yyyy");
        if (!d.isValid()) d = QDate::fromString(s, "MM/dd/yyyy");
        if (!d.isValid()) d = QDate::fromString(s, Qt::ISODate);
        return d.isValid() ? d.toString("yyyy-MM-dd") + " 00:00:00" : QString();
    };

    struct LineAgg {
        QString txnType;       // "SALE" or "REFUND"
        QString orderId;       // Customer Order # (matches VEEQO_ external_order_id)
        QString orderLine;
        QString sku;           // Partner Item Id
        QString desc;          // Partner Item Name
        QString shipState;
        QString fulfillment;
        QString postedAt;
        QString settlementId;
        int qty = 0;
        double prodSales = 0.0;
        double sellFees  = 0.0;
        double otherFees = 0.0;
        double salesTax  = 0.0;
    };

    struct StandaloneRow {
        QString extId;
        QString orderId;
        QString sku;
        QString shipState;
        QString fulfillment;
        QString postedAt;
        QString settlementId;
        QString txnType;       // "SHIPPING_LABEL", "OTHER_FEE", or "PAYOUT"
        double amount = 0.0;
        double otherFees = 0.0;
        QString desc;
    };

    QMap<QString, LineAgg> grouped;
    QList<StandaloneRow> standalone;
    QString periodSettlementId;
    int rawLinesProcessed = 0;

    while (!in.atEnd()) {
        const QString line = in.readLine();
        if (line.trimmed().isEmpty()) continue;

        const QStringList r = parseCsvLine(line);
        const QString firstCol = r.isEmpty() ? QString() : r[0].trimmed();
        if (firstCol.startsWith("Number of Lines", Qt::CaseInsensitive))
            continue;

        const QString csvType = field(r, "Transaction Type");
        if (csvType.isEmpty()) continue;
        ++rawLinesProcessed;

        const QString periodStart = field(r, "Period Start Date");
        const QString periodEnd   = field(r, "Period End Date");
        if (!periodEnd.isEmpty() && periodSettlementId.isEmpty())
            periodSettlementId = QString("WM_%1").arg(QDate::fromString(periodEnd, "M/d/yyyy").toString("yyyyMMdd"));

        const QString tl = csvType.toLower();
        if (tl == "paymentsummary") {
            if (!importPayouts) continue;
            const double totalPayable = parseMoney(field(r, "Total Payable"));
            const QString postedAt    = parseWmDate(field(r, "Transaction Posted Timestamp"));
            const QString desc        = QString("%1 (%2 - %3)")
                                     .arg(field(r, "Transaction Description"), periodStart, periodEnd);
            standalone.append({
                QString("WM_PAYOUT_%1").arg(periodSettlementId.isEmpty() ? postedAt.left(10) : periodSettlementId),
                QString(), QString(), QString(), QString(), postedAt, periodSettlementId,
                "PAYOUT", totalPayable, 0.0, desc.left(250)
            });
            continue;
        }

        const QString csvDesc   = field(r, "Transaction Description");
        const QString txnKey    = field(r, "Transaction Key");
        const QString orderId   = field(r, "Customer Order #");
        const QString orderLine = field(r, "Customer Order line #");
        const QString sku       = field(r, "Partner Item Id");
        const QString itemName  = field(r, "Partner Item Name");
        const QString state     = field(r, "Ship to State");
        const QString fulfill   = field(r, "Fulfillment Type");
        const QString postedAt  = parseWmDate(field(r, "Transaction Posted Timestamp"));
        const QString amtType   = field(r, "Amount Type").toLower();
        const double amt        = parseMoney(field(r, "Amount"));
        const int shipQty       = field(r, "Ship Qty").toInt();

        if (tl == "sale" || tl == "refund") {
            const QString txnType = (tl == "sale") ? "SALE" : "REFUND";
            const QString key = QString("%1|%2|%3|%4").arg(txnType, orderId, orderLine, sku);
            LineAgg &g = grouped[key];
            if (g.txnType.isEmpty()) {
                g.txnType      = txnType;
                g.orderId      = orderId;
                g.orderLine    = orderLine;
                g.sku          = sku;
                g.desc         = itemName.left(250);
                g.shipState    = state;
                g.fulfillment  = fulfill;
                g.postedAt     = postedAt;
                g.settlementId = periodSettlementId;
            }
            if (amtType == "product price") {
                g.prodSales += amt;
                if (shipQty > 0) g.qty = shipQty;
            } else if (amtType.contains("commission")) {
                g.sellFees += amt;
            } else if (amtType == "product tax") {
                g.salesTax += amt;
            } else if (amtType == "product tax withheld") {
                // Pass-through marketplace tax; excluded from net P&L amount
            } else {
                g.otherFees += amt;
            }
            continue;
        }

        // Service Fee / Return Shipping / Adjustments
        QString mappedType = "OTHER_FEE";
        if (csvDesc.contains("shipping", Qt::CaseInsensitive))
            mappedType = "SHIPPING_LABEL";
        else if (tl.contains("chargeback"))
            mappedType = "CHARGEBACK";
        else if (tl.contains("ad") || csvDesc.contains("sponsor", Qt::CaseInsensitive))
            mappedType = "AD_SPEND";

        const QString extId = QString("WM_CSV_%1_%2_%3_%4")
                                  .arg(txnKey.isEmpty() ? QString::number(rawLinesProcessed) : txnKey, orderId, sku, mappedType);
        standalone.append({
            extId, orderId, sku, state, fulfill, postedAt, periodSettlementId,
            mappedType, amt, amt,
            (csvDesc.isEmpty() ? itemName : csvDesc).left(250)
        });
    }

    QSqlDatabase db = m_db.database();
    if (!db.isOpen()) {
        QMessageBox::critical(this, tr("Database Error"), tr("Database connection is not open."));
        return;
    }

    QSqlQuery qUpsert(db);
    if (!qUpsert.prepare(R"SQL(
        INSERT INTO transactions (
            platform, external_txn_id, order_id, external_order_id, platform_sku,
            quantity, fulfillment, ship_state, settlement_id, posted_at, txn_type,
            amount, product_sales, shipping_credits, selling_fees, fba_fees, other_fees,
            sales_tax, currency_code, description, txn_status, release_date
        ) VALUES (
            'WALMART', :ext_id, NULL, :ext_order_id, :sku,
            :qty, :fulfillment, :ship_state, :settlement_id, :posted_at, :txn_type,
            :amount, :prod_sales, 0.00, :sell_fees, 0.00, :other_fees,
            :sales_tax, 'USD', :desc, 'Released', :release_date
        )
        ON DUPLICATE KEY UPDATE
            external_order_id = VALUES(external_order_id),
            platform_sku      = VALUES(platform_sku),
            quantity          = VALUES(quantity),
            fulfillment       = VALUES(fulfillment),
            ship_state        = VALUES(ship_state),
            settlement_id     = VALUES(settlement_id),
            posted_at         = VALUES(posted_at),
            txn_type          = VALUES(txn_type),
            amount            = VALUES(amount),
            product_sales     = VALUES(product_sales),
            selling_fees      = VALUES(selling_fees),
            other_fees        = VALUES(other_fees),
            sales_tax         = VALUES(sales_tax),
            description       = VALUES(description),
            txn_status        = VALUES(txn_status),
            release_date      = VALUES(release_date)
    )SQL")) {
        QMessageBox::critical(this, tr("SQL Error"), qUpsert.lastError().text());
        return;
    }

    int upserted = 0;
    int supplyUpserted = 0;
    int payoutsUpserted = 0;
    int skusCreated = 0;
    int negativeHits = 0;
    double totalSales = 0.0;
    double totalFees  = 0.0;
    double totalNet   = 0.0;
    QString firstError;
    QSet<QString> supplyOrdersSeen;

    db.transaction();

    for (auto it = grouped.cbegin(); it != grouped.cend(); ++it) {
        const LineAgg &g = it.value();
        const double amount = g.prodSales + g.sellFees + g.otherFees;
        const QString extId = QString("WM_CSV_%1_%2_%3_%4")
                                  .arg(g.orderId, g.orderLine, g.sku, g.txnType);

        qUpsert.bindValue(":ext_id",        extId);
        qUpsert.bindValue(":ext_order_id",  g.orderId.isEmpty() ? QVariant() : g.orderId);
        qUpsert.bindValue(":sku",           g.sku.isEmpty() ? QVariant() : g.sku);
        qUpsert.bindValue(":qty",           g.qty);
        qUpsert.bindValue(":fulfillment",   g.fulfillment.isEmpty() ? QVariant() : g.fulfillment);
        qUpsert.bindValue(":ship_state",    g.shipState.isEmpty() ? QVariant() : g.shipState);
        qUpsert.bindValue(":settlement_id", g.settlementId.isEmpty() ? QVariant() : g.settlementId);
        qUpsert.bindValue(":posted_at",     g.postedAt.isEmpty() ? QVariant() : g.postedAt);
        qUpsert.bindValue(":txn_type",      g.txnType);
        qUpsert.bindValue(":amount",        amount);
        qUpsert.bindValue(":prod_sales",    g.prodSales);
        qUpsert.bindValue(":sell_fees",     g.sellFees);
        qUpsert.bindValue(":other_fees",    g.otherFees);
        qUpsert.bindValue(":sales_tax",     g.salesTax);
        qUpsert.bindValue(":desc",          g.desc.isEmpty() ? QVariant() : g.desc);
        qUpsert.bindValue(":release_date",  g.postedAt.isEmpty() ? QVariant() : g.postedAt);

        if (!qUpsert.exec()) {
            if (firstError.isEmpty()) firstError = qUpsert.lastError().text();
            break;
        }
        ++upserted;
        totalSales += g.prodSales;
        totalFees  += g.sellFees + g.otherFees;
        totalNet   += amount;

        // Auto packaging supply OTHER_FEE with platform_sku populated for Profit per SKU
        const bool isNonZeroOrder = (g.txnType == "SALE") && (std::abs(g.prodSales) > 0.0001);
        if (addSupplyFee && isNonZeroOrder && !g.orderId.isEmpty() && !supplyOrdersSeen.contains(g.orderId)) {
            supplyOrdersSeen.insert(g.orderId);
            qUpsert.bindValue(":ext_id",        QString("WM_SUP_%1").arg(g.orderId));
            qUpsert.bindValue(":ext_order_id",  g.orderId);
            qUpsert.bindValue(":sku",           g.sku.isEmpty() ? QVariant() : g.sku);
            qUpsert.bindValue(":qty",           1);
            qUpsert.bindValue(":fulfillment",   g.fulfillment.isEmpty() ? QVariant() : g.fulfillment);
            qUpsert.bindValue(":ship_state",    g.shipState.isEmpty() ? QVariant() : g.shipState);
            qUpsert.bindValue(":settlement_id", g.settlementId.isEmpty() ? QVariant() : g.settlementId);
            qUpsert.bindValue(":posted_at",     g.postedAt.isEmpty() ? QVariant() : g.postedAt);
            qUpsert.bindValue(":txn_type",      "OTHER_FEE");
            qUpsert.bindValue(":amount",        supplyAmt);
            qUpsert.bindValue(":prod_sales",    0.0);
            qUpsert.bindValue(":sell_fees",     0.0);
            qUpsert.bindValue(":other_fees",    supplyAmt);
            qUpsert.bindValue(":sales_tax",     0.0);
            qUpsert.bindValue(":desc",          QString("Packaging supply (%1)").arg(g.orderId));
            qUpsert.bindValue(":release_date",  g.postedAt.isEmpty() ? QVariant() : g.postedAt);
            if (!qUpsert.exec()) {
                if (firstError.isEmpty()) firstError = qUpsert.lastError().text();
                break;
            }
            ++supplyUpserted;
            totalFees += supplyAmt;
            totalNet  += supplyAmt;
        }

        if (syncInventory && g.txnType == "SALE" && !g.sku.isEmpty() && g.qty > 0) {
            bool alreadyDeducted = false;
            {
                QSqlQuery qChk(db);
                qChk.prepare("SELECT 1 FROM inventory_movements WHERE movement_type = 'SALE' AND note LIKE ? LIMIT 1");
                qChk.addBindValue(QString("%%%1%%").arg(g.orderId));
                if (!qChk.exec()) {
                    firstError = qChk.lastError().text();
                    break;
                }
                alreadyDeducted = qChk.next();
                qChk.finish();
            }

            if (!alreadyDeducted) {
                const QDateTime eventTime = QDateTime::fromString(g.postedAt, "yyyy-MM-dd HH:mm:ss");
                deductSaleFifo(db, m_db, "WALMART", g.sku, g.desc, g.qty,
                               QString("WM CSV %1").arg(g.orderId),
                               eventTime.isValid() ? eventTime : QDateTime::currentDateTime(),
                               &skusCreated, &negativeHits);
            }
        }
    }

    // Backfill platform_sku on existing Veeqo/platform SHIPPING_LABEL rows
    if (firstError.isEmpty()) {
        QSqlQuery qLinkShip(db);
        if (!qLinkShip.exec(R"SQL(
        UPDATE transactions lbl
        JOIN (
            SELECT platform,
                   external_order_id,
                   MIN(platform_sku) AS platform_sku
            FROM transactions
            WHERE platform = 'WALMART'
              AND txn_type = 'SALE'
              AND external_order_id IS NOT NULL
              AND platform_sku IS NOT NULL
              AND TRIM(platform_sku) <> ''
            GROUP BY platform, external_order_id
        ) s
          ON s.platform = lbl.platform
         AND s.external_order_id = lbl.external_order_id
        SET lbl.platform_sku = s.platform_sku
        WHERE lbl.platform = 'WALMART'
          AND lbl.txn_type = 'SHIPPING_LABEL'
          AND (lbl.platform_sku IS NULL OR TRIM(lbl.platform_sku) = '')
    )SQL")) {
            firstError = qLinkShip.lastError().text();
        }
    }


    if (!firstError.isEmpty()) {
        db.rollback();
        QMessageBox::warning(this, tr("Walmart Import Rolled Back"), firstError);
        return;
    }

    db.commit();
    refreshAll();

    QMessageBox::information(this, tr("Walmart Import Complete"),
                             tr("Processed %1 CSV line(s)\n"
                                "• Upserted SALE/REFUND/FEE rows: %2\n"
                                "• Supply OTHER_FEE rows (WM_SUP_): %3\n"
                                "• PAYOUT rows: %4\n"
                                "• SKUs created: %5 | Negative hits: %6\n"
                                "• Product Sales/Refunds: $%7\n"
                                "• Fees + Supply: $%8\n"
                                "• Net (excl. PAYOUT & Veeqo labels): $%9")
                                 .arg(rawLinesProcessed)
                                 .arg(upserted)
                                 .arg(supplyUpserted)
                                 .arg(payoutsUpserted)
                                 .arg(skusCreated)
                                 .arg(negativeHits)
                                 .arg(totalSales, 0, 'f', 2)
                                 .arg(totalFees,  0, 'f', 2)
                                 .arg(totalNet,   0, 'f', 2));
}

void MainWindow::refreshOrderSkuList() {
    if (!m_db.isConnected() || !m_ordPlatform || !m_ordPlatformSku) return;
    UiHelpers::populateSkuCombo(m_ordPlatformSku, m_inv.getPlatformSkuList(m_ordPlatform->currentText()));
}

void MainWindow::refreshAll() {
    if (!m_db.isConnected()) return;
    int yr = m_yearSpin->value();
    DashboardKpis k = m_db.getDashboardKpis(yr);

    m_lblTotalSkus->setText(QString::number(k.totalSkus));
    m_lblLowStock->setText(QString("%1 (%2 neg)").arg(k.lowStockCount).arg(k.negativeStockCount));
    m_lblOrders->setText(QString::number(k.totalOrders));
    m_lblGrossSales->setText(QString("$%1").arg(k.grossSales, 0, 'f', 2));
    m_lblExpenses->setText(QString("$%1").arg(k.totalExpenses, 0, 'f', 2));
    m_lblNetProfit->setText(QString("$%1").arg(k.netProfit, 0, 'f', 2));
    m_lblPlNetSummary->setText(
        QString("Year %1  |  Net Contribution: $%2  -  Expenses: $%3  =  Net Profit: $%4")
            .arg(yr).arg(k.netContribution, 0, 'f', 2).arg(k.totalExpenses, 0, 'f', 2).arg(k.netProfit, 0, 'f', 2));

    auto skus = m_inv.getMasterSkuList();
    UiHelpers::populateSkuCombo(m_lotSku, skus);
    UiHelpers::populateSkuCombo(m_mapMasterSku, skus);
    if (m_txnSku) {
        UiHelpers::populateSkuCombo(m_txnSku, skus);
        m_txnSku->insertItem(0, "(None - Financial Only)", "");
        m_txnSku->setCurrentIndex(0);
    }
    refreshOrderSkuList();

    m_db.loadLowStock(m_lowStockModel);

    m_db.loadInventory(m_inventoryModel);
    m_skuTable->resizeColumnsToContents();
    m_skuTable->setColumnWidth(0, 140);
    m_skuTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_skuTable->setColumnHidden(7, true); // Active
    if (m_inventoryModel->columnCount() > 8) {
        m_skuTable->setColumnHidden(8, true); // Lots (drives red/yellow color)
    }

    m_db.loadInventoryLots(m_lotsModel);
    m_lotsTable->resizeColumnsToContents();

    m_db.loadListings(m_listingsModel);
    m_db.loadOrders(m_ordersModel);

    m_db.loadTransactions(m_txnModel);
    m_txnTable->setColumnHidden(0, true);  // Txn ID
    m_txnTable->setColumnHidden(5, true);  // Ref ID (external_txn_id)
    m_txnTable->setColumnHidden(16, true); // Tax (Ref)
    m_txnTable->setColumnHidden(17, true); // Status
    m_txnTable->setColumnHidden(18, true); // Release Date
    m_txnTable->setColumnHidden(19, true); // Settlement ID
    m_txnTable->setColumnHidden(20, true); // State

    m_db.loadExpenses(m_expenseModel);
    m_db.loadTaxSummary(m_taxModel, yr);
}

void MainWindow::onAddSku() {
    if (m_inv.addSku(m_skuCode->text(), m_skuTitle->text(), m_skuBrand->text(), m_skuBin->text(), m_skuReorder->value())) {
        m_skuCode->clear(); m_skuTitle->clear(); m_skuBrand->clear(); m_skuBin->clear(); refreshAll();
    } else QMessageBox::critical(this, "Insert Failed", m_db.lastError());
}

void MainWindow::onReceiveLot() {
    QString sku = UiHelpers::selectedSkuCode(m_lotSku);
    if (m_inv.receiveInventoryLot(sku, m_lotQty->value(), m_lotCost->value(), m_lotRef->text(), m_lotNote->text())) {
        if (auto *dtEdit = findChild<QDateTimeEdit*>("lotReceivedDate")) {
            if (!sku.isEmpty() && dtEdit->dateTime().isValid()) {
                qint64 newLotId = 0;
                {
                    QSqlQuery qSel(m_db.database());
                    qSel.prepare(
                        "SELECT l.lot_id FROM inventory_lots l "
                        "JOIN internal_skus s ON s.sku_id = l.sku_id "
                        "WHERE s.sku_code = :c "
                        "ORDER BY l.lot_id DESC LIMIT 1");
                    qSel.bindValue(":c", sku);
                    if (qSel.exec() && qSel.next()) newLotId = qSel.value(0).toLongLong();
                    qSel.finish();
                }
                if (newLotId > 0) {
                    QSqlQuery qUpd(m_db.database());
                    qUpd.prepare("UPDATE inventory_lots SET received_at = :dt WHERE lot_id = :lid");
                    qUpd.bindValue(":dt", dtEdit->dateTime().toString("yyyy-MM-dd HH:mm:ss"));
                    qUpd.bindValue(":lid", newLotId);
                    qUpd.exec();
                    qUpd.finish();
                }
            }
            dtEdit->setDateTime(QDateTime::currentDateTime());
        }

        if (auto *descEdit = findChild<QLineEdit*>("lotItemDesc")) {
            const QString newDesc = descEdit->text().trimmed();
            if (!newDesc.isEmpty() && !sku.isEmpty()) {
                QSqlQuery q(m_db.database());
                q.prepare("UPDATE internal_skus SET title = :t WHERE sku_code = :c");
                q.bindValue(":t", newDesc.left(200));
                q.bindValue(":c", sku);
                q.exec();
                q.finish();
            }
            descEdit->clear();
        }
        m_lotRef->clear(); m_lotNote->clear(); refreshAll();
    } else QMessageBox::critical(this, "Receive Failed", m_db.lastError());
}

void MainWindow::onLotsContextMenu(const QPoint &pos) {
    QModelIndex idx = m_lotsTable->indexAt(pos);
    if (!idx.isValid()) return;
    int r = m_lotsProxy ? m_lotsProxy->mapToSource(idx).row() : idx.row();
    qint64 lotId = m_lotsModel->index(r, 0).data().toLongLong();
    QVariant recVar = m_lotsModel->index(r, 1).data();
    QString sku = m_lotsModel->index(r, 2).data().toString();
    QString ref = m_lotsModel->index(r, 3).data().toString();
    double cost = m_lotsModel->index(r, 4).data().toDouble();
    int qrec = m_lotsModel->index(r, 5).data().toInt();

    QMenu menu(this);
    QAction *aEdit = menu.addAction(QString("Edit Lot #%1 (Cost / Qty / PO)...").arg(lotId));
    QAction *aDate = menu.addAction(QString("Change Lot #%1 Received Date...").arg(lotId));
    QAction *aDel = menu.addAction(QString("Delete Lot #%1...").arg(lotId));
    QAction *pick = menu.exec(m_lotsTable->viewport()->mapToGlobal(pos));

    if (pick == aEdit) {
        if (UiHelpers::showEditLotDialog(this, m_inv, m_db, lotId, sku, ref, cost, qrec)) refreshAll();
    } else if (pick == aDate) {
        QDateTime curDt = recVar.toDateTime();
        if (!curDt.isValid()) curDt = QDateTime::fromString(recVar.toString().trimmed(), Qt::ISODate);
        if (!curDt.isValid()) curDt = QDateTime::currentDateTime();

        QDialog dlg(this);
        dlg.setWindowTitle(QString("Received Date - Lot #%1 (%2)").arg(lotId).arg(sku));
        auto *form = new QFormLayout(&dlg);
        auto *dtEdit = new QDateTimeEdit(curDt, &dlg);
        dtEdit->setCalendarPopup(true);
        dtEdit->setDisplayFormat("yyyy-MM-dd HH:mm:ss");
        form->addRow("Received At:", dtEdit);

        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        form->addRow(btns);

        if (dlg.exec() == QDialog::Accepted) {
            QSqlQuery q(m_db.database());
            q.prepare("UPDATE inventory_lots SET received_at = :dt WHERE lot_id = :lid");
            q.bindValue(":dt", dtEdit->dateTime().toString("yyyy-MM-dd HH:mm:ss"));
            q.bindValue(":lid", lotId);
            if (q.exec()) {
                q.finish();
                refreshAll();
            } else {
                QMessageBox::critical(this, "Update Failed", q.lastError().text());
            }
        }
    } else if (pick == aDel) {
        if (QMessageBox::question(this, "Confirm Delete", QString("Delete Lot #%1 for %2?").arg(lotId).arg(sku)) == QMessageBox::Yes) {
            if (m_inv.deleteInventoryLot(lotId)) refreshAll();
            else QMessageBox::critical(this, "Delete Failed", m_db.lastError());
        }
    }
}


void MainWindow::onLowStockContextMenu(const QPoint &pos) {
    QModelIndex idx = m_lowStockTable->indexAt(pos);
    if (!idx.isValid()) return;
    int r = idx.row();
    QString sku = m_lowStockModel->index(r, 0).data().toString();
    QString title = m_lowStockModel->index(r, 1).data().toString();
    int qty = m_lowStockModel->index(r, 2).data().toInt();

    QMenu menu(this);
    QAction *aRec = menu.addAction("Receive Inventory...");
    QAction *aAdj = menu.addAction("Adjust / Fix Stock Count...");
    QAction *pick = menu.exec(m_lowStockTable->viewport()->mapToGlobal(pos));
    if (pick == aRec && UiHelpers::showReceiveDialog(this, m_inv, m_db, sku, title)) refreshAll();
    else if (pick == aAdj && UiHelpers::showAdjustDialog(this, m_inv, m_db, sku, title, qty)) refreshAll();
}

void MainWindow::onSkuContextMenu(const QPoint &pos) {
    QModelIndex idx = m_skuTable->indexAt(pos);
    if (!idx.isValid()) return;
    int r = idx.row();
    auto *model = m_skuTable->model();

    auto colVal = [&](const QStringList &names, int fallbackCol) -> QVariant {
        for (int c = 0; c < model->columnCount(); ++c) {
            QString h = model->headerData(c, Qt::Horizontal).toString().trimmed().toLower();
            for (const QString &n : names) {
                if (h == n || h.contains(n)) return model->index(r, c).data();
            }
        }
        return (fallbackCol >= 0 && fallbackCol < model->columnCount())
                   ? model->index(r, fallbackCol).data()
                   : QVariant();
    };

    QString skuCode = colVal({"sku code", "sku_code", "sku"}, 0).toString().trimmed();
    QString title = colVal({"title", "name"}, 1).toString();
    QString brand = colVal({"brand"}, 2).toString();
    QString upc = colVal({"upc", "ean"}, 3).toString();
    QString binLoc = colVal({"bin"}, 3).toString();
    int onHand = colVal({"on hand", "on_hand", "qty"}, 4).toInt();
    int reorderPt = colVal({"reorder"}, 6).toInt();

    if (skuCode.isEmpty()) return;

    QMenu menu(this);
    QAction *aBackfill = (onHand < 0)
                             ? menu.addAction(QString("Backfill Forgotten Purchase (Cover %1)...").arg(-onHand))
                             : nullptr;
    QAction *aReceive = menu.addAction("Receive New Stock Lot...");
    QAction *aAdjust = menu.addAction("Adjust Stock Qty...");
    QAction *aEdit = menu.addAction("Edit SKU Details...");
    QAction *aMerge = menu.addAction("Merge into Master SKU...");
    QAction *pick = menu.exec(m_skuTable->viewport()->mapToGlobal(pos));
    if (!pick) return;

    auto setNewestLotDate = [&](const QString &code, const QDateTime &dt) {
        if (code.isEmpty() || !dt.isValid()) return;
        qint64 newLotId = 0;
        {
            QSqlQuery qSel(m_db.database());
            qSel.prepare(
                "SELECT l.lot_id FROM inventory_lots l "
                "JOIN internal_skus s ON s.sku_id = l.sku_id "
                "WHERE s.sku_code = :c "
                "ORDER BY l.lot_id DESC LIMIT 1");
            qSel.bindValue(":c", code);
            if (qSel.exec() && qSel.next()) newLotId = qSel.value(0).toLongLong();
            qSel.finish();
        }
        if (newLotId > 0) {
            QSqlQuery qUpd(m_db.database());
            qUpd.prepare("UPDATE inventory_lots SET received_at = :dt WHERE lot_id = :lid");
            qUpd.bindValue(":dt", dt.toString("yyyy-MM-dd HH:mm:ss"));
            qUpd.bindValue(":lid", newLotId);
            qUpd.exec();
            qUpd.finish();
        }
    };


    if (aBackfill && pick == aBackfill) {
        QDialog dlg(this);
        dlg.setWindowTitle("Backfill Purchase - " + skuCode);
        auto *f = new QFormLayout(&dlg);

        auto *skuRow = new QHBoxLayout;
        auto *skuEdit = new QLineEdit(skuCode, &dlg);
        skuEdit->setReadOnly(true);
        auto *btnCopySku = new QPushButton("Copy", &dlg);
        btnCopySku->setAutoDefault(false);
        connect(btnCopySku, &QPushButton::clicked, &dlg, [skuCode, btnCopySku]() {
            QApplication::clipboard()->setText(skuCode);
            btnCopySku->setText("Copied!");
        });
        skuRow->addWidget(skuEdit, 1);
        skuRow->addWidget(btnCopySku);

        auto *qtySpin = new QSpinBox(&dlg);
        qtySpin->setRange(1, 10000);
        qtySpin->setValue(-onHand);
        auto *costSpin = new QDoubleSpinBox(&dlg);
        costSpin->setRange(0.0, 100000.0);
        costSpin->setDecimals(4);
        costSpin->setPrefix("$ ");
        auto *dtEdit = new QDateTimeEdit(QDateTime::currentDateTime(), &dlg);
        dtEdit->setCalendarPopup(true);
        dtEdit->setDisplayFormat("yyyy-MM-dd HH:mm");
        auto *refEdit = new QLineEdit("Store receipt", &dlg);

        f->addRow("SKU:", skuRow);
        f->addRow("Qty Bought:", qtySpin);
        f->addRow("Unit Cost:", costSpin);
        f->addRow("Received Date:", dtEdit);
        f->addRow("Source / Note:", refEdit);

        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        f->addRow(btns);

        if (dlg.exec() == QDialog::Accepted) {
            int covered = 0;
            if (m_inv.backfillShortageLot(skuCode, qtySpin->value(),
                                          costSpin->value(), refEdit->text().trimmed(),
                                          &covered)) {
                setNewestLotDate(skuCode, dtEdit->dateTime());
                refreshAll();
                statusBar()->showMessage(
                    QString("Backfilled %1 units (%2 uncosted sale(s) updated).")
                        .arg(qtySpin->value()).arg(covered), 5000);
            } else {
                QMessageBox::critical(this, "Backfill Failed", m_db.lastError());
            }
        }
        return;
    }

    if (pick == aReceive) {
        QDialog dlg(this);
        dlg.setWindowTitle("Receive Stock Lot - " + skuCode);
        auto *f = new QFormLayout(&dlg);

        auto *qtySpin = new QSpinBox(&dlg);
        qtySpin->setRange(1, 100000);
        qtySpin->setValue(1);
        auto *costSpin = new QDoubleSpinBox(&dlg);
        costSpin->setRange(0.0, 100000.0);
        costSpin->setDecimals(4);
        costSpin->setPrefix("$ ");
        auto *dtEdit = new QDateTimeEdit(QDateTime::currentDateTime(), &dlg);
        dtEdit->setCalendarPopup(true);
        dtEdit->setDisplayFormat("yyyy-MM-dd HH:mm");
        auto *refEdit = new QLineEdit(&dlg);
        auto *noteEdit = new QLineEdit(&dlg);

        f->addRow("SKU:", new QLabel(skuCode + " - " + title));
        f->addRow("Qty Received:", qtySpin);
        f->addRow("Unit Cost:", costSpin);
        f->addRow("Received Date:", dtEdit);
        f->addRow("PO / Ref:", refEdit);
        f->addRow("Note:", noteEdit);

        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        f->addRow(btns);

        if (dlg.exec() == QDialog::Accepted) {
            if (m_inv.receiveInventoryLot(skuCode, qtySpin->value(), costSpin->value(),
                                          refEdit->text().trimmed(), noteEdit->text().trimmed())) {
                setNewestLotDate(skuCode, dtEdit->dateTime());
                refreshAll();
                statusBar()->showMessage("Stock received and PURCHASE lot recorded.", 4000);
            } else {
                QMessageBox::critical(this, "Receive Failed", m_db.lastError());
            }
        }
        return;
    }


    if (pick == aAdjust) {
        if (UiHelpers::showAdjustDialog(this, m_inv, m_db, skuCode, title, onHand)) {
            QDialog dlg(this);
            dlg.setWindowTitle("Adjustment Date - " + skuCode);
            auto *f = new QFormLayout(&dlg);
            auto *dtEdit = new QDateTimeEdit(QDateTime::currentDateTime(), &dlg);
            dtEdit->setCalendarPopup(true);
            dtEdit->setDisplayFormat("yyyy-MM-dd HH:mm");
            f->addRow("Date:", dtEdit);

            auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
            connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
            connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
            f->addRow(btns);

            if (dlg.exec() == QDialog::Accepted) {
                qint64 newMovId = 0;
                {
                    QSqlQuery qSel(m_db.database());
                    qSel.prepare(
                        "SELECT m.movement_id FROM inventory_movements m "
                        "JOIN internal_skus s ON s.sku_id = m.sku_id "
                        "WHERE s.sku_code = :c "
                        "ORDER BY m.movement_id DESC LIMIT 1");
                    qSel.bindValue(":c", skuCode);
                    if (qSel.exec() && qSel.next()) newMovId = qSel.value(0).toLongLong();
                    qSel.finish();
                }
                if (newMovId > 0) {
                    QSqlQuery qUpd(m_db.database());
                    qUpd.prepare("UPDATE inventory_movements SET created_at = :dt WHERE movement_id = :mid");
                    qUpd.bindValue(":dt", dtEdit->dateTime().toString("yyyy-MM-dd HH:mm:ss"));
                    qUpd.bindValue(":mid", newMovId);
                    qUpd.exec();
                    qUpd.finish();
                }
            }
            refreshAll();
            statusBar()->showMessage("Stock adjusted.", 4000);
        }
        return;
    }


    if (pick == aEdit) {
        QDialog dlg(this);
        dlg.setWindowTitle("Edit SKU - " + skuCode);
        auto *f = new QFormLayout(&dlg);
        auto *skuEdit = new QLineEdit(skuCode, &dlg);
        skuEdit->setReadOnly(true);
        auto *titleEdit = new QLineEdit(title, &dlg);
        auto *brandEdit = new QLineEdit(brand, &dlg);
        auto *upcEdit = new QLineEdit(upc, &dlg);
        auto *binEdit = new QLineEdit(binLoc, &dlg);
        auto *reorderSpin = new QSpinBox(&dlg);
        reorderSpin->setRange(0, 100000);
        reorderSpin->setValue(reorderPt);

        f->addRow("SKU Code:", skuEdit);
        f->addRow("Title:", titleEdit);
        f->addRow("Brand:", brandEdit);
        f->addRow("UPC / EAN:", upcEdit);
        f->addRow("Bin Location:", binEdit);
        f->addRow("Reorder Point:", reorderSpin);

        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        f->addRow(btns);

        if (dlg.exec() == QDialog::Accepted) {
            QSqlQuery q(m_db.database());
            q.prepare("UPDATE internal_skus SET title = :t, brand = :b, upc_ean = :u, "
                      "bin_location = :bin, reorder_point = :rp WHERE sku_code = :c");
            q.bindValue(":t", titleEdit->text().trimmed());
            q.bindValue(":b", brandEdit->text().trimmed());
            q.bindValue(":u", upcEdit->text().trimmed());
            q.bindValue(":bin", binEdit->text().trimmed());
            q.bindValue(":rp", reorderSpin->value());
            q.bindValue(":c", skuCode);
            if (q.exec()) {
                refreshAll();
                statusBar()->showMessage("SKU details updated.", 4000);
            } else {
                QMessageBox::critical(this, "Update Failed", q.lastError().text());
            }
        }
        return;
    }

    if (pick == aMerge) {
        QDialog dlg(this);
        dlg.setWindowTitle("Merge Duplicate SKU - " + skuCode);
        auto *f = new QFormLayout(&dlg);

        auto *dupEdit = new QLineEdit(skuCode, &dlg);
        dupEdit->setReadOnly(true);

        auto *masterCombo = new QComboBox(&dlg);
        masterCombo->setMinimumWidth(360);
        UiHelpers::populateSkuCombo(masterCombo, m_inv.getMasterSkuList());
        int selfIdx = masterCombo->findData(skuCode, Qt::UserRole);
        if (selfIdx >= 0) masterCombo->removeItem(selfIdx);

        auto *platCombo = new QComboBox(&dlg);
        platCombo->addItems({"AMAZON", "EBAY", "WALMART"});

        auto *compQtySpin = new QSpinBox(&dlg);
        compQtySpin->setRange(1, 1000);
        compQtySpin->setValue(1);

        f->addRow("Duplicate SKU:", dupEdit);
        f->addRow("Merge Into Master:", masterCombo);
        f->addRow("Platform:", platCombo);
        f->addRow("Qty / Sale:", compQtySpin);

        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        f->addRow(btns);

        if (dlg.exec() != QDialog::Accepted) return;

        QString masterSku = UiHelpers::selectedSkuCode(masterCombo).trimmed();
        QString platform = platCombo->currentText();
        int compQty = compQtySpin->value();
        if (masterSku.isEmpty() || masterSku == skuCode) return;

        if (QMessageBox::question(
                this,
                "Confirm Merge",
                QString("Move all lots, movements, and stock count from %1 into %2,\n"
                        "map %3 listing %1 -> %2 (x%4), and deactivate %1?")
                    .arg(skuCode, masterSku, platform)
                    .arg(compQty)) != QMessageBox::Yes) {
            return;
        }

        QSqlDatabase db = m_db.database();
        if (!db.transaction()) {
            QMessageBox::critical(this, "Merge Failed", db.lastError().text());
            return;
        }

        qint64 dupId = 0, masterId = 0;
        int dupQty = 0;
        {
            QSqlQuery q(db);
            q.prepare("SELECT sku_id, on_hand_qty FROM internal_skus WHERE sku_code = :c LIMIT 1");
            q.bindValue(":c", skuCode);
            if (!q.exec() || !q.next()) {
                db.rollback();
                QMessageBox::critical(this, "Merge Failed", "Source SKU not found: " + skuCode);
                return;
            }
            dupId = q.value(0).toLongLong();
            dupQty = q.value(1).toInt();
            q.finish();

            q.prepare("SELECT sku_id FROM internal_skus WHERE sku_code = :c LIMIT 1");
            q.bindValue(":c", masterSku);
            if (!q.exec() || !q.next()) {
                db.rollback();
                QMessageBox::critical(this, "Merge Failed", "Master SKU not found: " + masterSku);
                return;
            }
            masterId = q.value(0).toLongLong();
            q.finish();
        }

        auto execOrFail = [&](QSqlQuery &q) -> bool {
            if (!q.exec()) {
                QString err = q.lastError().text();
                db.rollback();
                QMessageBox::critical(this, "Merge Failed", err);
                return false;
            }
            return true;
        };

        {
            QSqlQuery q(db);
            q.prepare("UPDATE inventory_lots SET sku_id = :mid WHERE sku_id = :did");
            q.bindValue(":mid", masterId);
            q.bindValue(":did", dupId);
            if (!execOrFail(q)) return;

            q.prepare("UPDATE inventory_movements SET sku_id = :mid WHERE sku_id = :did");
            q.bindValue(":mid", masterId);
            q.bindValue(":did", dupId);
            if (!execOrFail(q)) return;

            q.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty + :dq WHERE sku_id = :mid");
            q.bindValue(":dq", dupQty);
            q.bindValue(":mid", masterId);
            if (!execOrFail(q)) return;

            q.prepare("UPDATE internal_skus SET on_hand_qty = 0, is_active = 0 WHERE sku_id = :did");
            q.bindValue(":did", dupId);
            if (!execOrFail(q)) return;

            q.prepare("INSERT INTO marketplace_listings "
                      "(platform, account_code, platform_sku, listing_title, is_bundle) "
                      "VALUES (:p, 'MAIN', :psku, :title, :b) "
                      "ON DUPLICATE KEY UPDATE listing_title = VALUES(listing_title), is_bundle = VALUES(is_bundle)");
            q.bindValue(":p", platform);
            q.bindValue(":psku", skuCode);
            q.bindValue(":title", masterSku);
            q.bindValue(":b", compQty > 1 ? 1 : 0);
            if (!execOrFail(q)) return;

            q.prepare("SELECT listing_id FROM marketplace_listings "
                      "WHERE platform = :p AND platform_sku = :psku LIMIT 1");
            q.bindValue(":p", platform);
            q.bindValue(":psku", skuCode);
            if (!q.exec() || !q.next()) {
                QString err = q.lastError().text();
                db.rollback();
                QMessageBox::critical(this, "Merge Failed", err);
                return;
            }
            qint64 listingId = q.value(0).toLongLong();
            q.finish();

            q.prepare("DELETE FROM listing_bundle_items WHERE listing_id = :lid");
            q.bindValue(":lid", listingId);
            if (!execOrFail(q)) return;

            q.prepare("INSERT INTO listing_bundle_items (listing_id, sku_id, component_qty) "
                      "VALUES (:lid, :mid, :cq)");
            q.bindValue(":lid", listingId);
            q.bindValue(":mid", masterId);
            q.bindValue(":cq", compQty);
            if (!execOrFail(q)) return;
        }

        if (db.commit()) {
            refreshAll();
            statusBar()->showMessage(
                QString("Merged %1 into %2 and mapped %3 listing.").arg(skuCode, masterSku, platform), 5000);
        } else {
            db.rollback();
            QMessageBox::critical(this, "Merge Failed", db.lastError().text());
        }
    }
}




void MainWindow::onListingContextMenu(const QPoint &pos) {
    QModelIndex idx = m_listingsTable->indexAt(pos);
    if (!idx.isValid()) return;
    int r = idx.row();
    QString plat = m_listingsModel->index(r, 0).data().toString();
    QString pSku = m_listingsModel->index(r, 1).data().toString();
    QString extId = m_listingsModel->index(r, 2).data().toString();
    QString master = m_listingsModel->index(r, 3).data().toString();
    int compQty = m_listingsModel->index(r, 4).data().toInt();
    int onHand = m_listingsModel->index(r, 6).data().toInt();
    QString title = m_listingsModel->index(r, 7).data().toString();

    QMenu menu(this);
    QAction *aMap = menu.addAction("Change Master SKU Mapping...");
    QAction *aRec = menu.addAction("Receive Inventory for " + master + "...");
    QAction *aAdj = menu.addAction("Adjust / Fix Stock for " + master + "...");
    QAction *pick = menu.exec(m_listingsTable->viewport()->mapToGlobal(pos));
    if (pick == aRec && UiHelpers::showReceiveDialog(this, m_inv, m_db, master, title)) refreshAll();
    else if (pick == aAdj && UiHelpers::showAdjustDialog(this, m_inv, m_db, master, title, onHand)) refreshAll();
    else if (pick == aMap) {
        QDialog dlg(this);
        dlg.setWindowTitle("Update Mapping - " + pSku);
        auto *f = new QFormLayout(&dlg);
        auto *combo = new QComboBox(&dlg); combo->setMinimumWidth(360);
        UiHelpers::populateSkuCombo(combo, m_inv.getMasterSkuList());
        int ci = combo->findData(master, Qt::UserRole); if (ci >= 0) combo->setCurrentIndex(ci);
        auto *qs = new QSpinBox(&dlg); qs->setRange(1, 1000); qs->setValue(compQty > 0 ? compQty : 1);
        f->addRow("Master SKU:", combo); f->addRow("Qty / Sale:", qs);
        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        f->addRow(btns);
        if (dlg.exec() == QDialog::Accepted) {
            if (m_inv.mapListingToSku(plat, pSku, extId, title, UiHelpers::selectedSkuCode(combo), qs->value())) refreshAll();
            else QMessageBox::critical(this, "Mapping Failed", m_db.lastError());
        }
    }
}

void MainWindow::onOrdersContextMenu(const QPoint &pos) {
    QModelIndex idx = m_ordersTable->indexAt(pos);
    if (!idx.isValid()) return;
    int r = idx.row();
    qint64 orderId = m_ordersModel->index(r, 0).data().toLongLong();
    QDateTime purchasedAt = m_ordersModel->index(r, 1).data().toDateTime();
    QString platform = m_ordersModel->index(r, 2).data().toString();
    QString orderNum = m_ordersModel->index(r, 3).data().toString();
    QString platSku = m_ordersModel->index(r, 4).data().toString();
    int qty = m_ordersModel->index(r, 5).data().toInt();
    double unitPrice = m_ordersModel->index(r, 6).data().toDouble();
    double shipping = m_ordersModel->index(r, 8).data().toDouble();
    QString status = m_ordersModel->index(r, 9).data().toString();

    QMenu menu(this);
    QAction *aStat = menu.addAction("Change Order Status...");
    QAction *aEdit = menu.addAction("Edit Qty / Price / Shipping (Reverts && Recalculates)...");
    QAction *aDel = menu.addAction(QString("Delete Order %1 (Restores Stock && Removes Txns)...").arg(orderNum));
    QAction *pick = menu.exec(m_ordersTable->viewport()->mapToGlobal(pos));
    if (!pick) return;

    if (pick == aStat) {
        if (UiHelpers::showEditOrderStatusDialog(this, m_db, orderId, orderNum, status)) refreshAll();
    } else if (pick == aDel) {
        if (QMessageBox::question(this, "Confirm Delete",
                                  QString("Delete Order %1?\nThis will restore FIFO stock and remove linked SALE/FEE transactions.")
                                      .arg(orderNum)) == QMessageBox::Yes) {
            if (m_importer.deleteOrderAndRevert(orderId)) {
                refreshAll();
                statusBar()->showMessage("Order deleted, stock restored, and financials updated.", 4000);
            } else {
                QMessageBox::critical(this, "Delete Failed", m_db.lastError());
            }
        }
    } else if (pick == aEdit) {
        QDialog dlg(this);
        dlg.setWindowTitle("Edit Order - " + orderNum);
        auto *f = new QFormLayout(&dlg);
        auto *qs = new QSpinBox(&dlg); qs->setRange(1, 10000); qs->setValue(qty > 0 ? qty : 1);
        auto *ps = new QDoubleSpinBox(&dlg); ps->setRange(0, 1000000); ps->setDecimals(2); ps->setPrefix("$ "); ps->setValue(unitPrice);
        auto *ss = new QDoubleSpinBox(&dlg); ss->setRange(0, 100000); ss->setDecimals(2); ss->setPrefix("$ "); ss->setValue(shipping);
        f->addRow("Order #:", new QLabel(platform + " / " + orderNum + " (" + platSku + ")"));
        f->addRow("Qty:", qs);
        f->addRow("Unit Price:", ps);
        f->addRow("Shipping Paid:", ss);
        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        f->addRow(btns);

        if (dlg.exec() == QDialog::Accepted) {
            if (m_importer.deleteOrderAndRevert(orderId) &&
                m_importer.addOrderWithFifoDeduction(platform, orderNum, platSku,
                                                     qs->value(), ps->value(), ss->value(), 0.0,
                                                     purchasedAt)) {
                refreshAll();
                statusBar()->showMessage("Order updated; FIFO stock & P&L recalculated.", 4000);
            } else {
                QMessageBox::critical(this, "Edit Order Failed", m_db.lastError());
            }
        }
    }
}

void MainWindow::onTxnContextMenu(const QPoint &pos) {
    QModelIndex idx = m_txnTable->indexAt(pos);
    if (!idx.isValid()) return;
    int r = m_txnProxy ? m_txnProxy->mapToSource(idx).row() : idx.row();
    qint64 txnId = m_txnModel->index(r, 0).data().toLongLong();
    QDateTime postedAt = m_txnModel->index(r, 1).data().toDateTime();
    QString platform = m_txnModel->index(r, 2).data().toString();
    QString txnType = m_txnModel->index(r, 3).data().toString();
    double amount = m_txnModel->index(r, 4).data().toDouble();
    QString desc = m_txnModel->index(r, 6).data().toString();
    QString sku = m_txnModel->index(r, 8).data().toString().trimmed();
    int qty = m_txnModel->index(r, 9).data().toInt();

    QMenu menu(this);
    QAction *aEdit = menu.addAction("Edit Transaction...");
    QAction *aDel = menu.addAction(QString("Delete Transaction #%1").arg(txnId));
    QAction *pick = menu.exec(m_txnTable->viewport()->mapToGlobal(pos));
    if (!pick) return;

    if (pick == aEdit) {
        QDialog dlg(this);
        dlg.setWindowTitle(QString("Edit Transaction #%1").arg(txnId));
        auto *f = new QFormLayout(&dlg);
        auto *platBox = new QComboBox(&dlg);
        platBox->addItems({"AMAZON", "EBAY", "WALMART"});
        platBox->setCurrentText(platform);
        auto *typeBox = new QComboBox(&dlg);
        typeBox->addItems({"SALE", "REFUND", "REFERRAL_FEE", "FBA_FEE", "OTHER_FEE",
                           "SHIPPING_LABEL", "AD_SPEND", "CHARGEBACK", "PAYOUT"});
        typeBox->setCurrentText(txnType);
        auto *amtSpin = new QDoubleSpinBox(&dlg);
        amtSpin->setRange(-1000000.0, 1000000.0);
        amtSpin->setDecimals(2);
        amtSpin->setPrefix("$ ");
        amtSpin->setValue(amount);
        auto *descEdit = new QLineEdit(desc, &dlg);
        auto *dateEdit = new QDateTimeEdit(postedAt.isValid() ? postedAt : QDateTime::currentDateTime(), &dlg);
        dateEdit->setCalendarPopup(true);

        f->addRow("Date:", dateEdit);
        f->addRow("Platform:", platBox);
        f->addRow("Type:", typeBox);
        f->addRow("Amount:", amtSpin);
        f->addRow("Description:", descEdit);

        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        f->addRow(btns);

        if (dlg.exec() == QDialog::Accepted) {
            QSqlQuery q(m_db.database());
            q.prepare("UPDATE transactions SET posted_at = :dt, platform = :p, txn_type = :t, "
                      "amount = :a, description = :d WHERE txn_id = :id");
            q.bindValue(":dt", dateEdit->dateTime());
            q.bindValue(":p", platBox->currentText());
            q.bindValue(":t", typeBox->currentText());
            q.bindValue(":a", amtSpin->value());
            q.bindValue(":d", descEdit->text().trimmed());
            q.bindValue(":id", txnId);
            if (q.exec()) {
                refreshAll();
                statusBar()->showMessage("Transaction updated.", 4000);
            } else {
                QMessageBox::critical(this, "Update Failed", q.lastError().text());
            }
        }
    } else if (pick == aDel) {
        if (QMessageBox::question(this, "Confirm Delete",
                                  QString("Delete transaction #%1 (%2, $%3)?")
                                      .arg(txnId).arg(txnType).arg(amount, 0, 'f', 2)) == QMessageBox::Yes) {
            bool restoreStock = (txnType == "SALE" && !sku.isEmpty() && qty > 0 &&
                                 QMessageBox::question(this, "Restore Stock?",
                                                       QString("Also add %1 unit(s) of %2 back to on-hand inventory?").arg(qty).arg(sku),
                                                       QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) == QMessageBox::Yes);
            QSqlDatabase db = m_db.database();
            if (!db.transaction()) {
                QMessageBox::critical(this, "Delete Failed", db.lastError().text());
                return;
            }
            QSqlQuery delQ(db);
            delQ.prepare("DELETE FROM transactions WHERE txn_id = :id");
            delQ.bindValue(":id", txnId);
            if (!delQ.exec()) {
                db.rollback();
                QMessageBox::critical(this, "Delete Failed", delQ.lastError().text());
                return;
            }
            if (restoreStock) {
                QSqlQuery sq(db);
                sq.prepare("SELECT sku_id FROM internal_skus WHERE sku_code = :c LIMIT 1");
                sq.bindValue(":c", sku);
                if (sq.exec() && sq.next()) {
                    qint64 skuId = sq.value(0).toLongLong();
                    QSqlQuery mv(db);
                    mv.prepare("INSERT INTO inventory_movements (sku_id, movement_type, qty_delta, note, created_at) "
                               "VALUES (:sid, 'CANCEL', :d, :note, NOW())");
                    mv.bindValue(":sid", skuId);
                    mv.bindValue(":d", qty);
                    mv.bindValue(":note", QString("Deleted txn #%1").arg(txnId));
                    QSqlQuery upd(db);
                    upd.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty + :d WHERE sku_id = :sid");
                    upd.bindValue(":d", qty);
                    upd.bindValue(":sid", skuId);
                    if (!mv.exec() || !upd.exec()) {
                        db.rollback();
                        QMessageBox::critical(this, "Restore Failed", "Transaction kept; stock restore failed.");
                        return;
                    }
                }
            }
            if (db.commit()) {
                refreshAll();
                statusBar()->showMessage("Transaction deleted (inventory synced).", 4000);
            } else {
                db.rollback();
                QMessageBox::critical(this, "Delete Failed", db.lastError().text());
            }
        }
    }
}

void MainWindow::onExpenseContextMenu(const QPoint &pos) {
    QModelIndex idx = m_expenseTable->indexAt(pos);
    if (!idx.isValid()) return;
    int r = idx.row();
    qint64 id = m_expenseModel->index(r, 0).data().toLongLong();
    QDate dt = m_expenseModel->index(r, 1).data().toDate();
    QString cat = m_expenseModel->index(r, 2).data().toString();
    QString vendor = m_expenseModel->index(r, 3).data().toString();
    double amt = m_expenseModel->index(r, 4).data().toDouble();
    QString sc = m_expenseModel->index(r, 5).data().toString();
    QString notes = m_expenseModel->index(r, 7).data().toString();

    QMenu menu(this);
    QAction *aEdit = menu.addAction(QString("Edit Expense #%1...").arg(id));
    QAction *aDel = menu.addAction(QString("Delete Expense #%1...").arg(id));
    QAction *pick = menu.exec(m_expenseTable->viewport()->mapToGlobal(pos));
    if (pick == aEdit && UiHelpers::showEditExpenseDialog(this, m_finance, m_db, id, dt, cat, vendor, amt, sc, notes)) refreshAll();
    else if (pick == aDel && QMessageBox::question(this, "Confirm Delete", QString("Delete Expense #%1?").arg(id)) == QMessageBox::Yes) {
        if (m_finance.deleteExpense(id)) refreshAll();
        else QMessageBox::critical(this, "Delete Failed", m_db.lastError());
    }
}

void MainWindow::onMapListing() {
    if (m_inv.mapListingToSku(m_mapPlatform->currentText(), m_mapPlatformSku->text(), m_mapExternalId->text(),
                              m_mapTitle->text(), UiHelpers::selectedSkuCode(m_mapMasterSku), m_mapQty->value())) {
        m_mapPlatformSku->clear(); m_mapExternalId->clear(); m_mapTitle->clear(); refreshAll();
    } else QMessageBox::critical(this, "Mapping Failed", m_db.lastError());
}

void MainWindow::onAddOrder() {
    if (m_importer.addOrderWithFifoDeduction(m_ordPlatform->currentText(), m_ordExternalId->text(),
                                             UiHelpers::selectedSkuCode(m_ordPlatformSku), m_ordQty->value(),
                                             m_ordUnitPrice->value(), m_ordShipping->value(), m_ordTax->value())) {
        m_ordExternalId->clear(); refreshAll();
    } else QMessageBox::critical(this, "Order Failed", m_db.lastError());
}

void MainWindow::onImportAmazonCsv() {
    QString path = QFileDialog::getOpenFileName(this, "Import Amazon Unified Transaction CSV", "", "CSV Files (*.csv);;All Files (*)");
    if (path.isEmpty()) return;
    AmazonImportResult r = m_importer.importAmazonUnifiedCsv(path, true);
    refreshAll();
    QString msg = QString("Orders: %1\nOther Txns: %2\nSKUs auto-created: %3\nNegative stock hits: %4\nDuplicates skipped: %5\nTransfers skipped: %6\nFailed: %7")
                      .arg(r.ordersImported).arg(r.txnsImported).arg(r.skusAutoCreated)
                      .arg(r.negativeStockHits).arg(r.skippedDuplicates).arg(r.skippedTransfers).arg(r.failedRows);
    if (!r.log.isEmpty()) msg += "\n\n" + r.log.left(1500);
    QMessageBox::information(this, "Amazon Import Summary", msg);
}

void MainWindow::onImportOrdersCsv() {
    QString path = QFileDialog::getOpenFileName(this, "Import Simple Orders CSV", "", "CSV Files (*.csv);;All Files (*)");
    if (path.isEmpty()) return;
    int failed = 0; QString err;
    int ok = m_importer.importOrdersCsv(path, failed, err);
    refreshAll();
    QMessageBox::information(this, "CSV Import Result", QString("Imported: %1\nFailed: %2\n\n%3").arg(ok).arg(failed).arg(err));
}

void MainWindow::onAddTransaction() {
    QString platform = m_txnPlatform->currentText();
    QString txnType = m_txnType->currentText();
    double amount = m_txnAmount->value();
    QString refId = m_txnRef->text().trimmed();
    QString desc = m_txnDesc->text().trimmed();
    QString sku = m_txnSku ? m_txnSku->currentData(Qt::UserRole).toString().trimmed() : QString();
    int qty = m_txnQty ? m_txnQty->value() : 0;

    bool restockRefund = false;
    if (txnType == "REFUND" && !sku.isEmpty() && qty > 0) {
        restockRefund = (QMessageBox::question(
                             this, "Return to Stock?",
                             QString("Add %1 unit(s) of %2 back into inventory?").arg(qty).arg(sku),
                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes);
    }

    QSqlDatabase db = m_db.database();
    if (!db.transaction()) {
        QMessageBox::critical(this, "Transaction Failed", db.lastError().text());
        return;
    }

    QString extId = refId.isEmpty()
                        ? QString("MAN_%1_%2").arg(platform, QString::number(QDateTime::currentMSecsSinceEpoch()))
                        : refId;
    double prodSales = (txnType == "SALE" || txnType == "REFUND") ? amount : 0.0;
    double sellFee = (txnType == "REFERRAL_FEE") ? amount : 0.0;
    double fbaFee = (txnType == "FBA_FEE") ? amount : 0.0;
    double otherFee = (txnType == "OTHER_FEE" || txnType == "SHIPPING_LABEL" || txnType == "AD_SPEND" || txnType == "CHARGEBACK") ? amount : 0.0;

    {
        QSqlQuery q(db);
        q.prepare(
            "INSERT INTO transactions "
            "(platform, external_txn_id, external_order_id, platform_sku, quantity, posted_at, "
            " txn_type, amount, product_sales, selling_fees, fba_fees, other_fees, currency_code, description) "
            "VALUES (:p, :eid, :eoid, :sku, :qty, NOW(), :t, :amt, :ps, :sf, :ff, :of, 'USD', :desc)");
        q.bindValue(":p", platform);
        q.bindValue(":eid", extId);
        q.bindValue(":eoid", refId.isEmpty() ? QVariant() : QVariant(refId));
        q.bindValue(":sku", sku.isEmpty() ? QVariant() : QVariant(sku));
        q.bindValue(":qty", qty);
        q.bindValue(":t", txnType);
        q.bindValue(":amt", amount);
        q.bindValue(":ps", prodSales);
        q.bindValue(":sf", sellFee);
        q.bindValue(":ff", fbaFee);
        q.bindValue(":of", otherFee);
        q.bindValue(":desc", desc.left(255));
        if (!q.exec()) {
            QString err = q.lastError().text();
            db.rollback();
            QMessageBox::critical(this, "Transaction Failed", err);
            return;
        }
    }

    if (txnType == "SALE" && !sku.isEmpty() && qty > 0) {
        if (!deductSaleFifo(db, m_db, platform, sku, desc, qty,
                            QString("Manual SALE %1").arg(extId), QDateTime::currentDateTime())) {
            db.rollback();
            QMessageBox::critical(this, "Inventory Sync Failed", "Could not deduct FIFO stock for " + sku);
            return;
        }
    } else if (restockRefund) {
        qint64 skuId = 0;
        {
            QSqlQuery sq(db);
            sq.prepare("SELECT sku_id FROM internal_skus WHERE sku_code = :c LIMIT 1");
            sq.bindValue(":c", sku);
            if (sq.exec() && sq.next()) skuId = sq.value(0).toLongLong();
            sq.finish();
        }
        if (skuId > 0) {
            QSqlQuery mv(db);
            mv.prepare("INSERT INTO inventory_movements (sku_id, movement_type, qty_delta, note, created_at) "
                       "VALUES (:sid, 'RETURN', :d, :note, NOW())");
            mv.bindValue(":sid", skuId);
            mv.bindValue(":d", qty);
            mv.bindValue(":note", QString("Refund return %1").arg(extId));
            QSqlQuery upd(db);
            upd.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty + :d WHERE sku_id = :sid");
            upd.bindValue(":d", qty);
            upd.bindValue(":sid", skuId);
            if (!mv.exec() || !upd.exec()) {
                db.rollback();
                QMessageBox::critical(this, "Restock Failed", "Could not return stock for " + sku);
                return;
            }
        }
    }

    if (db.commit()) {
        m_txnRef->clear();
        m_txnDesc->clear();
        if (m_txnQty) m_txnQty->setValue(0);
        refreshAll();
        statusBar()->showMessage("Transaction saved and synced with inventory.", 4000);
    } else {
        db.rollback();
        QMessageBox::critical(this, "Transaction Failed", db.lastError().text());
    }
}

void MainWindow::onAddExpense() {
    if (m_finance.addExpense(m_expDate->date(), m_expCategory->currentText(), m_expVendor->text(),
                             m_expAmount->value(), m_expSchedC->text(), m_expReceipt->text(), m_expNotes->text())) {
        m_expVendor->clear(); m_expSchedC->clear(); m_expReceipt->clear(); m_expNotes->clear(); refreshAll();
    } else QMessageBox::critical(this, "Expense Failed", m_db.lastError());
}

void MainWindow::onImportSettlement() {
    const QString filePath = QFileDialog::getOpenFileName(
        this,
        tr("Import Amazon Monthly Unified Transaction CSV"),
        QString(),
        tr("CSV Files (*.csv);;All Files (*)"));
    if (filePath.isEmpty()) return;

    QDialog optsDlg(this);
    optsDlg.setWindowTitle(tr("Import Options"));
    auto *vbox = new QVBoxLayout(&optsDlg);
    auto *form = new QFormLayout();

    auto *chkSyncInv = new QCheckBox(tr("Sync inventory movements (uncheck when re-importing)"), &optsDlg);
    chkSyncInv->setChecked(false);

    auto *chkAddSupply = new QCheckBox(tr("Auto-add packaging supply OTHER_FEE per distinct non-zero Order"), &optsDlg);
    chkAddSupply->setChecked(true);

    auto *spinSupply = new QDoubleSpinBox(&optsDlg);
    spinSupply->setPrefix("$");
    spinSupply->setRange(0.0, 100.0);
    spinSupply->setDecimals(2);
    spinSupply->setValue(1.50);

    auto *chkTransfers = new QCheckBox(tr("Import bank Transfer rows as PAYOUT (excluded from P&L)"), &optsDlg);
    chkTransfers->setChecked(true);

    vbox->addWidget(chkSyncInv);
    vbox->addWidget(chkAddSupply);
    form->addRow(tr("Supply charge per order:"), spinSupply);
    vbox->addLayout(form);
    vbox->addWidget(chkTransfers);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &optsDlg);
    connect(btns, &QDialogButtonBox::accepted, &optsDlg, &QDialog::accept);
    connect(btns, &QDialogButtonBox::rejected, &optsDlg, &QDialog::reject);
    vbox->addWidget(btns);

    if (optsDlg.exec() != QDialog::Accepted) return;

    const bool syncInventory = chkSyncInv->isChecked();
    const bool addSupplyFee  = chkAddSupply->isChecked();
    const double supplyAmt   = -std::abs(spinSupply->value());
    const bool importPayouts = chkTransfers->isChecked();

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QMessageBox::critical(this, tr("Import Error"), tr("Could not open CSV file:\n%1").arg(file.errorString()));
        return;
    }

    QTextStream in(&file);
    in.setEncoding(QStringConverter::Utf8);

    QHash<QString, int> col;
    while (!in.atEnd()) {
        const QString line = in.readLine();
        if (line.contains("date/time", Qt::CaseInsensitive) &&
            line.contains("settlement id", Qt::CaseInsensitive)) {
            const QStringList headers = parseCsvLine(line);
            for (int i = 0; i < headers.size(); ++i)
                col.insert(headers[i].toLower(), i);
            break;
        }
    }
    if (!col.contains("date/time") || !col.contains("selling fees") || !col.contains("type")) {
        QMessageBox::critical(this, tr("Import Error"),
                              tr("Could not locate Amazon Monthly Unified Transaction header row."));
        return;
    }

    auto field = [&](const QStringList &row, const char *name) -> QString {
        const int idx = col.value(QString::fromLatin1(name).toLower(), -1);
        return (idx >= 0 && idx < row.size()) ? row[idx] : QString();
    };

    QSqlDatabase db = m_db.database();
    if (!db.transaction()) {
        QMessageBox::critical(this, tr("SQL Error"), db.lastError().text());
        return;
    }

    QSqlQuery lookupOrder(db);
    lookupOrder.prepare("SELECT order_id FROM orders WHERE platform = 'AMAZON' AND external_order_id = :oid LIMIT 1");

    QSqlQuery qUpsert(db);
    if (!qUpsert.prepare(R"SQL(
        INSERT INTO transactions (
            platform, external_txn_id, order_id, external_order_id, platform_sku,
            quantity, fulfillment, ship_state, settlement_id, posted_at, txn_type,
            amount, product_sales, shipping_credits, selling_fees, fba_fees, other_fees,
            sales_tax, currency_code, description, txn_status, release_date
        ) VALUES (
            'AMAZON', :ext_id, :order_id, :ext_order_id, :sku,
            :qty, :fulfillment, :ship_state, :settlement_id, :posted_at, :txn_type,
            :amount, :prod_sales, :ship_cr, :sell_fees, :fba_fees, :other_fees,
            :sales_tax, 'USD', :desc, :status, :release_date
        )
        ON DUPLICATE KEY UPDATE
            order_id          = VALUES(order_id),
            external_order_id = VALUES(external_order_id),
            platform_sku      = VALUES(platform_sku),
            quantity          = VALUES(quantity),
            fulfillment       = VALUES(fulfillment),
            ship_state        = VALUES(ship_state),
            settlement_id     = VALUES(settlement_id),
            posted_at         = VALUES(posted_at),
            txn_type          = VALUES(txn_type),
            amount            = VALUES(amount),
            product_sales     = VALUES(product_sales),
            shipping_credits  = VALUES(shipping_credits),
            selling_fees      = VALUES(selling_fees),
            fba_fees          = VALUES(fba_fees),
            other_fees        = VALUES(other_fees),
            sales_tax         = VALUES(sales_tax),
            description       = VALUES(description),
            txn_status        = VALUES(txn_status),
            release_date      = VALUES(release_date)
    )SQL")) {
        db.rollback();
        QMessageBox::critical(this, tr("SQL Error"), qUpsert.lastError().text());
        return;
    }

    int dataRowIdx = 0;
    int upserted = 0;
    int supplyUpserted = 0;
    int skippedPayouts = 0;
    int autoCreatedSkus = 0;
    int negativeHits = 0;
    int failed = 0;
    QString firstError;
    QSet<QString> supplyOrdersSeen;
    QSet<QString> unknownTypes;

    while (!in.atEnd()) {
        const QString rawLine = in.readLine();
        if (rawLine.trimmed().isEmpty()) continue;

        const QStringList r = parseCsvLine(rawLine);
        if (r.size() < 6) continue;
        ++dataRowIdx;

        const QString csvType = field(r, "type").trimmed();
        QSet<QString> rowUnknown;
        const QString txnType = mapAmzTxnType(csvType, &rowUnknown);
        const bool isUnknownType = !rowUnknown.isEmpty();
        if (isUnknownType) unknownTypes.insert(csvType);

        if (txnType == "PAYOUT" && !importPayouts) {
            ++skippedPayouts;
            continue;
        }

        const QString settlementId = field(r, "settlement id").left(64);
        const QString orderId      = field(r, "order id").left(64);
        const QString sku          = field(r, "sku").left(100);
        const QString qtyStr       = field(r, "quantity");
        const int qty              = qtyStr.isEmpty() ? 0 : qtyStr.toInt();
        const QString fulfillment  = field(r, "fulfillment").left(32);
        const QString shipState    = field(r, "order state").left(32);
        const QDateTime postedDt   = parseAmzDateTime(field(r, "date/time"));
        const QDateTime releaseDt  = parseAmzDateTime(field(r, "Transaction Release Date"));
        const QString status       = field(r, "Transaction Status").left(32);
        QString desc               = field(r, "description").trimmed();
        if (isUnknownType) {
            desc = QString("[RAW: %1] %2").arg(csvType, desc);
        }
        desc = desc.left(250);

        const double prodSales    = parseMoney(field(r, "product sales"));
        const double shipCredits  = parseMoney(field(r, "shipping credits"));
        const double promoRebates = parseMoney(field(r, "promotional rebates"));
        const double giftWrap     = parseMoney(field(r, "gift wrap credits"));
        const double sellFees     = parseMoney(field(r, "selling fees"));
        const double fbaFees      = parseMoney(field(r, "fba fees"));
        const double otherTxnFees = parseMoney(field(r, "other transaction fees"));
        const double otherCol     = parseMoney(field(r, "other"));
        const double prodTax      = parseMoney(field(r, "product sales tax"));
        const double shipTax      = parseMoney(field(r, "shipping credits tax"));

        const double otherFees = otherTxnFees + otherCol + promoRebates + giftWrap;
        const double salesTax  = prodTax + shipTax;
        const double amount    = prodSales + shipCredits + sellFees + fbaFees + otherFees;

        QVariant orderIdVar = QVariant(QMetaType(QMetaType::LongLong));
        if (!orderId.isEmpty()) {
            lookupOrder.bindValue(":oid", orderId);
            if (lookupOrder.exec() && lookupOrder.next()) {
                orderIdVar = lookupOrder.value(0).toLongLong();
            }
            lookupOrder.finish();
        }

        const QString extId = QString("AMZ_CSV_%1_%2_%3_%4_%5")
                                  .arg(settlementId)
                                  .arg(dataRowIdx)
                                  .arg(orderId)
                                  .arg(sku)
                                  .arg(typeTagForExtId(txnType));

        qUpsert.bindValue(":ext_id",        extId);
        qUpsert.bindValue(":order_id",      orderIdVar);
        qUpsert.bindValue(":ext_order_id",  orderId.isEmpty() ? QVariant() : QVariant(orderId));
        qUpsert.bindValue(":sku",           sku.isEmpty() ? QVariant() : QVariant(sku));
        qUpsert.bindValue(":qty",           qty);
        qUpsert.bindValue(":fulfillment",   fulfillment.isEmpty() ? QVariant() : QVariant(fulfillment));
        qUpsert.bindValue(":ship_state",    shipState.isEmpty() ? QVariant() : QVariant(shipState));
        qUpsert.bindValue(":settlement_id", settlementId.isEmpty() ? QVariant() : QVariant(settlementId));
        qUpsert.bindValue(":posted_at",     postedDt.isValid() ? QVariant(postedDt) : QVariant(QDateTime::currentDateTime()));
        qUpsert.bindValue(":txn_type",      txnType);
        qUpsert.bindValue(":amount",        amount);
        qUpsert.bindValue(":prod_sales",    prodSales);
        qUpsert.bindValue(":ship_cr",       shipCredits);
        qUpsert.bindValue(":sell_fees",     sellFees);
        qUpsert.bindValue(":fba_fees",      fbaFees);
        qUpsert.bindValue(":other_fees",    otherFees);
        qUpsert.bindValue(":sales_tax",     salesTax);
        qUpsert.bindValue(":desc",          desc.isEmpty() ? QVariant() : QVariant(desc));
        qUpsert.bindValue(":status",        status.isEmpty() ? QVariant() : QVariant(status));
        qUpsert.bindValue(":release_date",  releaseDt.isValid() ? QVariant(releaseDt) : QVariant(QMetaType(QMetaType::QDateTime)));

        if (!qUpsert.exec()) {
            ++failed;
            if (firstError.isEmpty())
                firstError = QString("Row %1 (%2): %3").arg(dataRowIdx).arg(extId, qUpsert.lastError().text());
            continue;
        }
        ++upserted;

        const bool isNonZeroOrder = (txnType == "SALE") && (std::abs(prodSales) > 0.0001 || std::abs(amount) > 0.0001);
        if (addSupplyFee && isNonZeroOrder && !orderId.isEmpty() && !supplyOrdersSeen.contains(orderId)) {
            supplyOrdersSeen.insert(orderId);
            qUpsert.bindValue(":ext_id",        QString("AMZ_SUP_%1").arg(orderId));
            qUpsert.bindValue(":order_id",      orderIdVar);
            qUpsert.bindValue(":ext_order_id",  orderId);
            qUpsert.bindValue(":sku",           sku.isEmpty() ? QVariant() : QVariant(sku));
            qUpsert.bindValue(":qty",           1);
            qUpsert.bindValue(":fulfillment",   fulfillment.isEmpty() ? QVariant() : QVariant(fulfillment));
            qUpsert.bindValue(":ship_state",    shipState.isEmpty() ? QVariant() : QVariant(shipState));
            qUpsert.bindValue(":settlement_id", settlementId.isEmpty() ? QVariant() : QVariant(settlementId));
            qUpsert.bindValue(":posted_at",     postedDt.isValid() ? QVariant(postedDt) : QVariant(QDateTime::currentDateTime()));
            qUpsert.bindValue(":txn_type",      "OTHER_FEE");
            qUpsert.bindValue(":amount",        supplyAmt);
            qUpsert.bindValue(":prod_sales",    0.0);
            qUpsert.bindValue(":ship_cr",       0.0);
            qUpsert.bindValue(":sell_fees",     0.0);
            qUpsert.bindValue(":fba_fees",      0.0);
            qUpsert.bindValue(":other_fees",    supplyAmt);
            qUpsert.bindValue(":sales_tax",     0.0);
            qUpsert.bindValue(":desc",          QString("Packaging supply ($%1) | %2").arg(-supplyAmt, 0, 'f', 2).arg(orderId).left(250));
            qUpsert.bindValue(":status",        status.isEmpty() ? QVariant() : QVariant(status));
            qUpsert.bindValue(":release_date",  releaseDt.isValid() ? QVariant(releaseDt) : QVariant(QMetaType(QMetaType::QDateTime)));
            if (qUpsert.exec()) ++supplyUpserted;
        }

        if (syncInventory && txnType == "SALE" && !sku.isEmpty() && qty > 0) {
            bool alreadyDeducted = false;
            {
                QSqlQuery qChk(db);
                qChk.prepare("SELECT 1 FROM inventory_movements WHERE movement_type = 'SALE' AND note LIKE ? LIMIT 1");
                qChk.addBindValue(QString("%%%1%%").arg(orderId));
                if (!qChk.exec()) {
                    ++failed;
                    if (firstError.isEmpty())
                        firstError = QString("Row %1: qChk failed: %2").arg(dataRowIdx).arg(qChk.lastError().text());
                    qChk.finish();
                    continue;
                }
                alreadyDeducted = qChk.next();
                qChk.finish();
            }

            if (!alreadyDeducted) {
                if (!deductSaleFifo(db, m_db, "AMAZON", sku, desc, qty,
                                    QString("AMZ CSV %1").arg(orderId), postedDt,
                                    &autoCreatedSkus, &negativeHits)) {
                    ++failed;
                    if (firstError.isEmpty())
                        firstError = QString("Row %1: FIFO inventory deduction failed for %2").arg(dataRowIdx).arg(sku);
                }
            }
        }
    }

    if (failed > 0) {
        db.rollback();
        QMessageBox::warning(this, tr("Import Rolled Back"),
                             tr("%1 row(s) failed; transaction rolled back.\n\nFirst error:\n%2").arg(failed).arg(firstError));
        return;
    }

    if (db.commit()) {
        refreshAll();
        QString summary = tr("Processed %1 Amazon row(s)\n"
                             "• Upserted transactions: %2\n"
                             "• Supply OTHER_FEE rows: %3\n"
                             "• Skipped PAYOUT rows: %4\n"
                             "• SKUs auto-created: %5\n"
                             "• Negative stock hits: %6\n"
                             "• Sync Inventory: %7")
                              .arg(dataRowIdx)
                              .arg(upserted)
                              .arg(supplyUpserted)
                              .arg(skippedPayouts)
                              .arg(autoCreatedSkus)
                              .arg(negativeHits)
                              .arg(syncInventory ? tr("Yes") : tr("No"));
        if (!unknownTypes.isEmpty()) {
            summary += tr("\n\nNew CSV type(s) mapped to OTHER_FEE (tagged [RAW: ...]):\n- %1")
            .arg(unknownTypes.values().join("\n- "));
        }
        QMessageBox::information(this, tr("Import Complete"), summary);
    } else {
        db.rollback();
        QMessageBox::critical(this, tr("Import Failed"), db.lastError().text());
    }
}


void MainWindow::onImportVeeqoShipping() {
    QString path = QFileDialog::getOpenFileName(
        this,
        "Import Veeqo Shipping Report CSV",
        "",
        "CSV Files (*.csv);;All Files (*)");
    if (path.isEmpty()) return;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QMessageBox::critical(this, "Import Failed", "Could not open file:\n" + file.errorString());
        return;
    }

    QTextStream in(&file);
    in.setEncoding(QStringConverter::Utf8);

    if (in.atEnd()) {
        QMessageBox::critical(this, "Import Failed", "CSV file is empty.");
        return;
    }

    QStringList hdr = parseCsvLine(in.readLine());
    QHash<QString, int> col;
    for (int i = 0; i < hdr.size(); ++i) {
        col.insert(hdr[i].trimmed().toLower(), i);
    }

    if (!col.contains("shipped date") || !col.contains("order id") || !col.contains("total label cost")) {
        QMessageBox::critical(this, "Import Failed",
                              "Not a recognized Veeqo Shipping CSV (missing Shipped Date / Order ID / Total Label Cost).");
        return;
    }

    auto field = [&](const QStringList &row, const QString &name) -> QString {
        int idx = col.value(name.toLower(), -1);
        return (idx >= 0 && idx < row.size()) ? row[idx].trimmed() : QString();
    };

    static const QRegularExpression amzOrderRe("^\\d{3}-\\d{7}-\\d{7}$");
    static const QRegularExpression ebayOrderRe("^\\d{2}-\\d{5}-\\d{5}$");

    QSqlDatabase db = m_db.database();
    if (!db.transaction()) {
        QMessageBox::critical(this, "Import Failed", db.lastError().text());
        return;
    }

    QSqlQuery existsQ(db);
    existsQ.prepare("SELECT 1 FROM transactions WHERE external_txn_id = :eid LIMIT 1");

    QSqlQuery lookupSaleQ(db);
    lookupSaleQ.prepare("SELECT order_id, platform_sku FROM transactions "
                        "WHERE external_order_id = :oid AND txn_type = 'SALE' LIMIT 1");

    QSqlQuery insQ(db);
    insQ.prepare(
        "INSERT INTO transactions "
        "(platform, external_txn_id, order_id, external_order_id, platform_sku, quantity, "
        " ship_state, posted_at, txn_type, amount, other_fees, currency_code, description, txn_status) "
        "VALUES "
        "(:p, :eid, :oid, :eoid, :sku, 1, :state, :dt, 'SHIPPING_LABEL', :amt, :amt, :cur, :desc, :status)");

    int insAmz = 0, insWm = 0, insEbay = 0, skippedDup = 0, failed = 0;
    double sumAmz = 0.0, sumWm = 0.0, sumEbay = 0.0;

    while (!in.atEnd()) {
        QString line = in.readLine();
        if (line.trimmed().isEmpty()) continue;
        QStringList row = parseCsvLine(line);
        if (row.size() < 6) continue;

        QString shippedStr = field(row, "shipped date");
        QString store = field(row, "store");
        QString orderId = field(row, "order id");
        QString carrier = field(row, "carrier");
        QString service = field(row, "service");
        QString tracking = field(row, "tracking id");
        QString status = field(row, "tracking status");
        QString currency = field(row, "currency");
        if (currency.isEmpty()) currency = "USD";
        QString shipState = field(row, "ship to state");
        if (shipState.contains("Anonymized", Qt::CaseInsensitive)) shipState.clear();

        double rawCost = parseMoney(field(row, "total label cost"));
        if (rawCost <= 0.0001) continue;
        double negCost = -rawCost;

        QString platform = "AMAZON";
        if (store.contains("walmart", Qt::CaseInsensitive)) platform = "WALMART";
        else if (amzOrderRe.match(orderId).hasMatch()) platform = "AMAZON";
        else if (ebayOrderRe.match(orderId).hasMatch()) platform = "EBAY";

        QString extTxnId = tracking.isEmpty()
                               ? QString("VEEQO_%1_%2").arg(orderId, shippedStr)
                               : QString("VEEQO_%1").arg(tracking);

        existsQ.bindValue(":eid", extTxnId);
        if (!existsQ.exec()) {
            ++failed;
            continue;
        }
        if (existsQ.next()) {
            ++skippedDup;
            existsQ.finish();
            continue;
        }
        existsQ.finish();

        QVariant orderIdVar = QVariant(QMetaType(QMetaType::LongLong));
        QString sku;
        if (!orderId.isEmpty()) {
            lookupSaleQ.bindValue(":oid", orderId);
            if (lookupSaleQ.exec() && lookupSaleQ.next()) {
                if (!lookupSaleQ.value(0).isNull()) orderIdVar = lookupSaleQ.value(0).toLongLong();
                sku = lookupSaleQ.value(1).toString().trimmed();
            }
            lookupSaleQ.finish();
        }

        QDateTime postedAt = QDateTime::fromString(shippedStr, "yyyy-MM-dd HH:mm:ss");
        if (!postedAt.isValid()) postedAt = QDateTime::currentDateTime();

        QString desc = QString("Veeqo | %1 | %2 | %3").arg(carrier, service, tracking).left(255);

        insQ.bindValue(":p", platform);
        insQ.bindValue(":eid", extTxnId);
        insQ.bindValue(":oid", orderIdVar);
        insQ.bindValue(":eoid", orderId.isEmpty() ? QVariant() : QVariant(orderId));
        insQ.bindValue(":sku", sku.isEmpty() ? QVariant() : QVariant(sku));
        insQ.bindValue(":state", shipState.isEmpty() ? QVariant() : QVariant(shipState));
        insQ.bindValue(":dt", postedAt);
        insQ.bindValue(":amt", negCost);
        insQ.bindValue(":cur", currency);
        insQ.bindValue(":desc", desc);
        insQ.bindValue(":status", status.isEmpty() ? QVariant() : QVariant(status));

        if (!insQ.exec()) {
            ++failed;
            continue;
        }

        if (platform == "WALMART") { ++insWm; sumWm += negCost; }
        else if (platform == "EBAY") { ++insEbay; sumEbay += negCost; }
        else { ++insAmz; sumAmz += negCost; }
    }

    if (db.commit()) {
        refreshAll();
        QMessageBox::information(
            this,
            "Veeqo Shipping Imported",
            QString("AMAZON: %1 labels ($%2)\n"
                    "WALMART: %3 labels ($%4)\n"
                    "EBAY: %5 labels ($%6)\n\n"
                    "Total labels: %7 ($%8)\n"
                    "Duplicates skipped: %9\n"
                    "Failed: %10")
                .arg(insAmz).arg(sumAmz, 0, 'f', 2)
                .arg(insWm).arg(sumWm, 0, 'f', 2)
                .arg(insEbay).arg(sumEbay, 0, 'f', 2)
                .arg(insAmz + insWm + insEbay)
                .arg(sumAmz + sumWm + sumEbay, 0, 'f', 2)
                .arg(skippedDup)
                .arg(failed));
    } else {
        db.rollback();
        QMessageBox::critical(this, "Import Failed", db.lastError().text());
    }
}

void MainWindow::onRecostUncostedSales() {
    struct LotAvail { qint64 lotId; double unitCost; int remaining; };
    struct Pending { qint64 movementId; qint64 skuId; int needQty; QString note; };

    QSqlDatabase db = m_db.database();
    QList<Pending> pending;
    QSet<qint64> affectedSkus;

    {
        QSqlQuery qNulls(db);
        if (!qNulls.exec(R"SQL(
            SELECT movement_id, sku_id, qty_delta, note
            FROM inventory_movements
            WHERE movement_type = 'SALE' AND (unit_cost IS NULL OR lot_id IS NULL)
            ORDER BY created_at ASC, movement_id ASC
        )SQL")) {
            QMessageBox::critical(this, tr("Recost Error"), qNulls.lastError().text());
            return;
        }
        while (qNulls.next()) {
            const int qty = std::abs(qNulls.value("qty_delta").toInt());
            if (qty <= 0) continue;
            const qint64 skuId = qNulls.value("sku_id").toLongLong();
            pending.append({qNulls.value("movement_id").toLongLong(), skuId, qty, qNulls.value("note").toString()});
            affectedSkus.insert(skuId);
        }
        qNulls.finish();
    }

    if (pending.isEmpty()) {
        QMessageBox::information(this, tr("Recost Uncosted Sales"),
                                 tr("All SALE movements already have a lot and unit cost."));
        return;
    }

    int fixedRows = 0;
    double addedCogs = 0.0;
    int stillShort = 0;

    if (!db.transaction()) {
        QMessageBox::critical(this, tr("Recost Error"), db.lastError().text());
        return;
    }

    for (const qint64 skuId : affectedSkus) {
        QList<LotAvail> lots;
        {
            QSqlQuery qLots(db);
            qLots.prepare(R"SQL(
                SELECT lot_id, unit_cost, qty_remaining
                FROM inventory_lots
                WHERE sku_id = ? AND qty_remaining > 0
                ORDER BY received_at ASC, lot_id ASC
            )SQL");
            qLots.addBindValue(skuId);
            if (!qLots.exec()) continue;
            while (qLots.next()) {
                lots.append({qLots.value("lot_id").toLongLong(),
                             qLots.value("unit_cost").toDouble(),
                             qLots.value("qty_remaining").toInt()});
            }
            qLots.finish();
        }

        int lotIdx = 0;
        for (const auto &p : pending) {
            if (p.skuId != skuId) continue;
            while (lotIdx < lots.size() && lots[lotIdx].remaining < p.needQty)
                ++lotIdx;
            if (lotIdx >= lots.size()) {
                ++stillShort;
                continue;
            }
            LotAvail &lot = lots[lotIdx];
            QString cleanedNote = p.note;
            cleanedNote.remove(" [shortage]");

            QSqlQuery qUpdMv(db);
            qUpdMv.prepare("UPDATE inventory_movements SET lot_id = ?, unit_cost = ?, note = ? WHERE movement_id = ?");
            qUpdMv.addBindValue(lot.lotId);
            qUpdMv.addBindValue(lot.unitCost);
            qUpdMv.addBindValue(cleanedNote);
            qUpdMv.addBindValue(p.movementId);
            const bool okMv = qUpdMv.exec();
            qUpdMv.finish();

            if (okMv) {
                QSqlQuery qUpdLot(db);
                qUpdLot.prepare("UPDATE inventory_lots SET qty_remaining = qty_remaining - ? WHERE lot_id = ?");
                qUpdLot.addBindValue(p.needQty);
                qUpdLot.addBindValue(lot.lotId);
                qUpdLot.exec();
                qUpdLot.finish();

                lot.remaining -= p.needQty;
                ++fixedRows;
                addedCogs += p.needQty * lot.unitCost;
            }
        }
    }

    if (db.commit()) {
        refreshAll();
        QMessageBox::information(this, tr("Recost Complete"),
                                 tr("Recosted %1 SALE movement(s) (+$%2 COGS).\nStill uncosted (insufficient lot stock): %3")
                                     .arg(fixedRows)
                                     .arg(addedCogs, 0, 'f', 2)
                                     .arg(stillShort));
    } else {
        db.rollback();
        QMessageBox::critical(this, tr("Recost Error"), db.lastError().text());
    }
}

