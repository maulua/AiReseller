#include "db/inventoryrepo.h"

InventoryRepo::InventoryRepo(DatabaseManager &db) : m_db(db) {}

QList<QPair<QString, QString>> InventoryRepo::getMasterSkuList() {
    QList<QPair<QString, QString>> list;
    QSqlQuery q(m_db.database());
    if (q.exec("SELECT sku_code, title FROM internal_skus ORDER BY sku_code ASC")) {
        while (q.next()) list.append({ q.value(0).toString(), q.value(1).toString() });
    }
    return list;
}

bool InventoryRepo::addSku(const QString &skuCode, const QString &title,
                           const QString &brand, const QString &binLocation,
                           int reorderPoint) {
    QSqlQuery q(m_db.database());
    q.prepare("INSERT INTO internal_skus (sku_code, title, brand, bin_location, reorder_point, created_at) "
              "VALUES (:code, :title, :brand, :bin, :rp, NOW())");
    q.bindValue(":code", skuCode.trimmed());
    q.bindValue(":title", title.trimmed().left(250));
    q.bindValue(":brand", brand.trimmed());
    q.bindValue(":bin", binLocation.trimmed());
    q.bindValue(":rp", reorderPoint);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); return false; }
    return true;
}

bool InventoryRepo::receiveInventoryLot(const QString &skuCode, int qtyReceived,
                                        double unitCost, const QString &sourceRef,
                                        const QString &note) {
    QSqlDatabase db = m_db.database();
    if (qtyReceived <= 0) { m_db.setLastError("Quantity must be greater than 0."); return false; }
    if (!db.transaction()) { m_db.setLastError(db.lastError().text()); return false; }

    QSqlQuery q(db);
    q.prepare("SELECT sku_id FROM internal_skus WHERE sku_code = :code LIMIT 1");
    q.bindValue(":code", skuCode.trimmed());
    if (!q.exec() || !q.next()) { m_db.setLastError("SKU not found: " + skuCode); db.rollback(); return false; }
    qint64 skuId = q.value(0).toLongLong();

    q.prepare("INSERT INTO inventory_lots "
              "(sku_id, received_at, source_ref, unit_cost, qty_received, qty_remaining) "
              "VALUES (:sid, NOW(), :ref, :cost, :qty, :qty)");
    q.bindValue(":sid", skuId);
    q.bindValue(":ref", sourceRef.trimmed());
    q.bindValue(":cost", unitCost);
    q.bindValue(":qty", qtyReceived);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); db.rollback(); return false; }

    qint64 lotId = m_db.lastInsertedId(q);
    if (lotId == 0) { db.rollback(); return false; }

    q.prepare("INSERT INTO inventory_movements "
              "(sku_id, lot_id, movement_type, qty_delta, unit_cost, note, created_at) "
              "VALUES (:sid, :lid, 'RECEIVE', :qty, :cost, :note, NOW())");
    q.bindValue(":sid", skuId);
    q.bindValue(":lid", lotId);
    q.bindValue(":qty", qtyReceived);
    q.bindValue(":cost", unitCost);
    q.bindValue(":note", note.trimmed());
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); db.rollback(); return false; }

    q.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty + :qty WHERE sku_id = :sid");
    q.bindValue(":qty", qtyReceived);
    q.bindValue(":sid", skuId);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); db.rollback(); return false; }

    if (!db.commit()) { m_db.setLastError(db.lastError().text()); db.rollback(); return false; }
    return true;
}

bool InventoryRepo::updateInventoryLot(qint64 lotId, double newUnitCost,
                                       int newQtyReceived, const QString &newSourceRef) {
    QSqlDatabase db = m_db.database();
    if (newQtyReceived < 0) { m_db.setLastError("Qty cannot be negative."); return false; }
    if (!db.transaction()) { m_db.setLastError(db.lastError().text()); return false; }

    QSqlQuery q(db);
    q.prepare("SELECT sku_id, qty_received, qty_remaining FROM inventory_lots WHERE lot_id = :lid FOR UPDATE");
    q.bindValue(":lid", lotId);
    if (!q.exec() || !q.next()) { m_db.setLastError("Lot not found."); db.rollback(); return false; }
    qint64 skuId = q.value(0).toLongLong();
    int oldReceived = q.value(1).toInt();
    int oldRemaining = q.value(2).toInt();
    int delta = newQtyReceived - oldReceived;

    q.prepare("UPDATE inventory_lots SET unit_cost = :cost, qty_received = :qrec, "
              "qty_remaining = :qrem, source_ref = :ref WHERE lot_id = :lid");
    q.bindValue(":cost", newUnitCost);
    q.bindValue(":qrec", newQtyReceived);
    q.bindValue(":qrem", oldRemaining + delta);
    q.bindValue(":ref", newSourceRef.trimmed());
    q.bindValue(":lid", lotId);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); db.rollback(); return false; }

    q.prepare("UPDATE inventory_movements SET unit_cost = :cost WHERE lot_id = :lid");
    q.bindValue(":cost", newUnitCost);
    q.bindValue(":lid", lotId);
    q.exec();

    if (delta != 0) {
        q.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty + :d WHERE sku_id = :sid");
        q.bindValue(":d", delta);
        q.bindValue(":sid", skuId);
        q.exec();

        q.prepare("INSERT INTO inventory_movements "
                  "(sku_id, lot_id, movement_type, qty_delta, unit_cost, note, created_at) "
                  "VALUES (:sid, :lid, 'ADJUST', :d, :cost, 'Edited inbound lot qty', NOW())");
        q.bindValue(":sid", skuId);
        q.bindValue(":lid", lotId);
        q.bindValue(":d", delta);
        q.bindValue(":cost", newUnitCost);
        q.exec();
    }

    if (!db.commit()) { m_db.setLastError(db.lastError().text()); db.rollback(); return false; }
    return true;
}

bool InventoryRepo::deleteInventoryLot(qint64 lotId) {
    QSqlDatabase db = m_db.database();
    if (!db.transaction()) { m_db.setLastError(db.lastError().text()); return false; }

    QSqlQuery q(db);
    q.prepare("SELECT sku_id, qty_remaining FROM inventory_lots WHERE lot_id = :lid FOR UPDATE");
    q.bindValue(":lid", lotId);
    if (!q.exec() || !q.next()) { m_db.setLastError("Lot not found."); db.rollback(); return false; }
    qint64 skuId = q.value(0).toLongLong();
    int qtyRem = q.value(1).toInt();

    q.prepare("DELETE FROM inventory_movements WHERE lot_id = :lid");
    q.bindValue(":lid", lotId);
    q.exec();

    q.prepare("DELETE FROM inventory_lots WHERE lot_id = :lid");
    q.bindValue(":lid", lotId);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); db.rollback(); return false; }

    if (qtyRem != 0) {
        q.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty - :q WHERE sku_id = :sid");
        q.bindValue(":q", qtyRem);
        q.bindValue(":sid", skuId);
        q.exec();
    }

    if (!db.commit()) { m_db.setLastError(db.lastError().text()); db.rollback(); return false; }
    return true;
}

bool InventoryRepo::adjustSkuStock(const QString &skuCode, int newOnHandQty,
                                   double unitCostIfAdding, const QString &note) {
    QSqlDatabase db = m_db.database();
    if (!db.transaction()) { m_db.setLastError(db.lastError().text()); return false; }

    QSqlQuery q(db);
    q.prepare("SELECT sku_id, on_hand_qty FROM internal_skus WHERE sku_code = :code LIMIT 1 FOR UPDATE");
    q.bindValue(":code", skuCode.trimmed());
    if (!q.exec() || !q.next()) { m_db.setLastError("SKU not found: " + skuCode); db.rollback(); return false; }
    qint64 skuId = q.value(0).toLongLong();
    int oldQty = q.value(1).toInt();
    int delta = newOnHandQty - oldQty;
    if (delta == 0) { db.commit(); return true; }

    qint64 lotId = 0;
    if (delta > 0) {
        q.prepare("INSERT INTO inventory_lots "
                  "(sku_id, received_at, source_ref, unit_cost, qty_received, qty_remaining) "
                  "VALUES (:sid, NOW(), 'ADJUST', :cost, :q, :q)");
        q.bindValue(":sid", skuId);
        q.bindValue(":cost", unitCostIfAdding);
        q.bindValue(":q", delta);
        if (!q.exec()) { m_db.setLastError(q.lastError().text()); db.rollback(); return false; }
        lotId = m_db.lastInsertedId(q);
    }

    q.prepare("INSERT INTO inventory_movements "
              "(sku_id, lot_id, movement_type, qty_delta, unit_cost, note, created_at) "
              "VALUES (:sid, :lid, 'ADJUST', :d, :cost, :note, NOW())");
    q.bindValue(":sid", skuId);
    q.bindValue(":lid", lotId > 0 ? QVariant(lotId) : QVariant());
    q.bindValue(":d", delta);
    q.bindValue(":cost", delta > 0 ? unitCostIfAdding : 0.0);
    q.bindValue(":note", QString("Adjust %1 -> %2: %3").arg(oldQty).arg(newOnHandQty).arg(note.trimmed()));
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); db.rollback(); return false; }

    q.prepare("UPDATE internal_skus SET on_hand_qty = :newq WHERE sku_id = :sid");
    q.bindValue(":newq", newOnHandQty);
    q.bindValue(":sid", skuId);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); db.rollback(); return false; }

    if (!db.commit()) { m_db.setLastError(db.lastError().text()); db.rollback(); return false; }
    return true;
}

bool InventoryRepo::mapListingToSku(const QString &platform, const QString &platformSku,
                                    const QString &externalId, const QString &listingTitle,
                                    const QString &internalSkuCode, int componentQty) {
    QSqlDatabase db = m_db.database();
    if (platformSku.trimmed().isEmpty() || internalSkuCode.trimmed().isEmpty() || componentQty <= 0) {
        m_db.setLastError("Platform SKU, Master SKU, and Qty > 0 are required.");
        return false;
    }
    if (!db.transaction()) { m_db.setLastError(db.lastError().text()); return false; }

    QSqlQuery q(db);
    q.prepare("SELECT sku_id FROM internal_skus WHERE sku_code = :code LIMIT 1");
    q.bindValue(":code", internalSkuCode.trimmed());
    if (!q.exec() || !q.next()) { m_db.setLastError("Master SKU not found."); db.rollback(); return false; }
    qint64 skuId = q.value(0).toLongLong();

    qint64 listingId = 0;
    q.prepare("SELECT listing_id FROM marketplace_listings WHERE platform = :p AND platform_sku = :ps LIMIT 1");
    q.bindValue(":p", platform);
    q.bindValue(":ps", platformSku.trimmed());
    if (q.exec() && q.next()) {
        listingId = q.value(0).toLongLong();
    } else {
        q.prepare("INSERT INTO marketplace_listings "
                  "(platform, account_code, platform_sku, external_id, listing_title, is_bundle, safety_buffer, sync_enabled) "
                  "VALUES (:p, 'MAIN', :ps, :eid, :title, :b, 0, 1)");
        q.bindValue(":p", platform);
        q.bindValue(":ps", platformSku.trimmed());
        q.bindValue(":eid", externalId.trimmed());
        q.bindValue(":title", listingTitle.trimmed().left(250));
        q.bindValue(":b", componentQty > 1 ? 1 : 0);
        if (!q.exec()) { m_db.setLastError(q.lastError().text()); db.rollback(); return false; }
        listingId = m_db.lastInsertedId(q);
    }

    q.prepare("INSERT INTO listing_bundle_items (listing_id, sku_id, component_qty) "
              "VALUES (:lid, :sid, :q) ON DUPLICATE KEY UPDATE component_qty = :q2");
    q.bindValue(":lid", listingId);
    q.bindValue(":sid", skuId);
    q.bindValue(":q", componentQty);
    q.bindValue(":q2", componentQty);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); db.rollback(); return false; }

    q.prepare("UPDATE marketplace_listings SET is_bundle = "
              "(SELECT CASE WHEN COUNT(*) > 1 OR COALESCE(MAX(component_qty), 0) > 1 THEN 1 ELSE 0 END "
              " FROM listing_bundle_items WHERE listing_id = :l1) WHERE listing_id = :l2");
    q.bindValue(":l1", listingId);
    q.bindValue(":l2", listingId);
    q.exec();

    if (!db.commit()) { m_db.setLastError(db.lastError().text()); db.rollback(); return false; }
    return true;
}

QList<QPair<QString, QString>> InventoryRepo::getPlatformSkuList(const QString &platform) {
    QList<QPair<QString, QString>> list;
    QSqlQuery q(m_db.database());
    q.prepare("SELECT platform_sku, COALESCE(listing_title, '') "
              "FROM marketplace_listings WHERE platform = :p "
              "ORDER BY platform_sku ASC");
    q.bindValue(":p", platform);
    if (q.exec()) {
        while (q.next()) {
            list.append({ q.value(0).toString(), q.value(1).toString() });
        }
    }
    return list;
}
// In inventoryrepo.cpp
bool InventoryRepo::updateSkuDetails(const QString &skuCode, const QString &title,
                                     const QString &brand, const QString &binLocation,
                                     int reorderPoint) {
    QSqlQuery q(m_db.database());
    q.prepare("UPDATE internal_skus "
              "SET title = :title, brand = :brand, bin_location = :bin, reorder_point = :rp "
              "WHERE sku_code = :code");
    q.bindValue(":title", title.trimmed().left(250));
    q.bindValue(":brand", brand.trimmed());
    q.bindValue(":bin", binLocation.trimmed());
    q.bindValue(":rp", reorderPoint);
    q.bindValue(":code", skuCode.trimmed());
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); return false; }
    return true;
}
