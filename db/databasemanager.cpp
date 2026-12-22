#include "db/databasemanager.h"
#include <QDebug>
#include <QDate>
DatabaseManager::DatabaseManager() {
    if (QSqlDatabase::contains("aidb_connection")) {
        m_db = QSqlDatabase::database("aidb_connection");
    } else {
        m_db = QSqlDatabase::addDatabase("QODBC", "aidb_connection");
    }

    QString connStr = QString(
        "DRIVER={MariaDB ODBC 3.2 Driver};"
        "SERVER=127.0.0.1;"
        "PORT=3306;"
        "DATABASE=aidb;"
        "UID=root;"
        "PWD=Killall;"
        );
    m_db.setDatabaseName(connStr);
}

DatabaseManager::~DatabaseManager() {
    if (m_db.isOpen()) m_db.close();
}

bool DatabaseManager::connect() {
    if (m_db.isOpen()) return true;
    if (m_db.open()) return true;
    m_lastError = m_db.lastError().text();
    qDebug() << "Connection failed:" << m_lastError;
    return false;
}

bool DatabaseManager::isConnected() const { return m_db.isOpen(); }
QString DatabaseManager::lastError() const { return m_lastError; }
void DatabaseManager::setLastError(const QString &err) { m_lastError = err; }
QSqlDatabase DatabaseManager::database() const { return m_db; }

qint64 DatabaseManager::lastInsertedId(QSqlQuery &) {
    QSqlQuery idQ(m_db);
    if (idQ.exec("SELECT LAST_INSERT_ID()") && idQ.next()) {
        return idQ.value(0).toLongLong();
    }
    m_lastError = "LAST_INSERT_ID failed: " + idQ.lastError().text();
    return 0;
}

DashboardKpis DatabaseManager::getDashboardKpis(int taxYear) {
    DashboardKpis k;

    {
        QSqlQuery q(m_db);
        if (q.exec("SELECT COUNT(*), "
                   "SUM(CASE WHEN (on_hand_qty - reserved_qty) <= reorder_point THEN 1 ELSE 0 END), "
                   "SUM(CASE WHEN on_hand_qty < 0 THEN 1 ELSE 0 END) "
                   "FROM internal_skus WHERE is_active = 1") && q.next()) {
            k.totalSkus = q.value(0).toInt();
            k.lowStockCount = q.value(1).toInt();
            k.negativeStockCount = q.value(2).toInt();
        } else if (q.lastError().isValid()) {
            qDebug() << "[KPI-1]" << q.lastError().text();
        }
        q.finish();
    }

    {
        QSqlQuery q(m_db);
        const QString sql = QString(
                                "SELECT COUNT(DISTINCT external_order_id) "
                                "FROM transactions "
                                "WHERE txn_type = 'SALE' "
                                "  AND external_order_id IS NOT NULL "
                                "  AND TRIM(external_order_id) <> '' "
                                "  AND YEAR(posted_at) = %1").arg(taxYear);
        if (q.exec(sql) && q.next()) {
            k.totalOrders = q.value(0).toInt();
        } else if (q.lastError().isValid()) {
            qDebug() << "[KPI-2]" << q.lastError().text();
        }
        q.finish();
    }

    {
        QSqlQuery q(m_db);
        const QString sql = QString(
                                "SELECT "
                                "  ROUND(COALESCE(SUM(CASE WHEN txn_type = 'SALE' THEN (product_sales + shipping_credits) ELSE 0 END), 0), 2), "
                                "  ROUND(COALESCE(SUM(CASE WHEN txn_type NOT IN ('TAX_COLLECTED','TAX_REMITTED','PAYOUT','COGS') THEN amount ELSE 0 END), 0), 2) "
                                "FROM transactions "
                                "WHERE YEAR(posted_at) = %1").arg(taxYear);
        if (q.exec(sql) && q.next()) {
            k.grossSales = q.value(0).toDouble();
            k.netContribution = q.value(1).toDouble();
        } else if (q.lastError().isValid()) {
            qDebug() << "[KPI-3]" << q.lastError().text();
        }
        q.finish();
    }

    {
        QSqlQuery q(m_db);
        if (q.exec(QString("SELECT COALESCE(SUM(amount), 0) FROM expenses WHERE YEAR(expense_date) = %1").arg(taxYear)) && q.next()) {
            k.totalExpenses = q.value(0).toDouble();
        } else if (q.lastError().isValid()) {
            qDebug() << "[KPI-4]" << q.lastError().text();
        }
        q.finish();
    }

    k.netProfit = k.netContribution - k.totalExpenses;
    return k;
}



bool DatabaseManager::updateOrderStatus(qint64 orderId, const QString &newStatus) {
    QSqlQuery q(m_db);
    q.prepare("UPDATE orders SET order_status = :s WHERE order_id = :id");
    q.bindValue(":s", newStatus);
    q.bindValue(":id", orderId);
    if (!q.exec()) { m_lastError = q.lastError().text(); return false; }
    return true;
}

void DatabaseManager::loadLowStock(QSqlQueryModel *model) {
    model->setQuery(
        "SELECT sku_code AS 'SKU', title AS 'Title', "
        "on_hand_qty AS 'On Hand', reserved_qty AS 'Reserved', "
        "(on_hand_qty - reserved_qty) AS 'Available', "
        "reorder_point AS 'Reorder Pt', bin_location AS 'Bin' "
        "FROM internal_skus "
        "WHERE is_active = 1 AND (on_hand_qty - reserved_qty) <= reorder_point "
        "ORDER BY on_hand_qty ASC", m_db);
}

void DatabaseManager::loadInventory(QSqlQueryModel *model) {
    model->setQuery(
        "SELECT s.sku_code AS 'SKU', s.title AS 'Title', s.brand AS 'Brand', "
        "s.bin_location AS 'Bin', s.on_hand_qty AS 'On Hand', "
        "s.reserved_qty AS 'Reserved', s.reorder_point AS 'Reorder Pt', "
        "s.is_active AS 'Active', "
        "(SELECT COUNT(*) FROM inventory_lots l WHERE l.sku_id = s.sku_id) AS 'Lots' "
        "FROM internal_skus s "
        "WHERE s.is_active = 1 "
        "ORDER BY (s.on_hand_qty < 0) DESC, s.sku_code ASC", m_db);
}

void DatabaseManager::loadInventoryLots(QSqlQueryModel *model) {
    model->setQuery(
        "SELECT l.lot_id AS 'Lot ID', l.received_at AS 'Received', s.sku_code AS 'SKU', "
        "l.source_ref AS 'PO / Ref', l.unit_cost AS 'Unit Cost', "
        "l.qty_received AS 'Received Qty', l.qty_remaining AS 'Remaining', "
        "(l.unit_cost * l.qty_remaining) AS 'Remaining Value', "
        "s.title AS 'Item Description' "
        "FROM inventory_lots l "
        "JOIN internal_skus s ON s.sku_id = l.sku_id "
        "ORDER BY l.received_at DESC LIMIT 200", m_db);
}


void DatabaseManager::loadListings(QSqlQueryModel *model) {
    model->setQuery(
        "SELECT ml.platform AS 'Platform', ml.platform_sku AS 'Platform SKU', "
        "ml.external_id AS 'ASIN / Item ID', s.sku_code AS 'Master SKU', "
        "bi.component_qty AS 'Qty / Sale', ml.is_bundle AS 'Bundle', "
        "s.on_hand_qty AS 'Master On Hand', ml.listing_title AS 'Listing Title' "
        "FROM marketplace_listings ml "
        "JOIN listing_bundle_items bi ON bi.listing_id = ml.listing_id "
        "JOIN internal_skus s ON s.sku_id = bi.sku_id "
        "ORDER BY (s.on_hand_qty < 0) DESC, ml.platform, ml.platform_sku", m_db);
}

void DatabaseManager::loadOrders(QSqlQueryModel *model) {
    model->setQuery(
        "SELECT o.order_id AS 'Order ID', o.purchased_at AS 'Date', o.platform AS 'Platform', "
        "o.external_order_id AS 'Order #', ol.platform_sku AS 'Platform SKU', "
        "ol.qty_ordered AS 'Qty', ol.unit_price AS 'Unit Price', "
        "ol.line_cogs AS 'COGS', o.shipping_paid AS 'Shipping', "
        "o.order_status AS 'Status' "
        "FROM orders o "
        "LEFT JOIN order_lines ol ON ol.order_id = o.order_id "
        "ORDER BY o.purchased_at DESC LIMIT 300", m_db);
}

void DatabaseManager::loadTransactions(QSqlQueryModel *model) {
    model->setQuery(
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
        "ORDER BY posted_at DESC, txn_id DESC "
        "LIMIT 1000",
        m_db);
}


void DatabaseManager::loadExpenses(QSqlQueryModel *model) {
    model->setQuery(
        "SELECT expense_id AS 'Exp ID', expense_date AS 'Date', category AS 'Category', "
        "vendor AS 'Vendor', amount AS 'Amount', "
        "schedule_c_line AS 'Sched C', receipt_ref AS 'Receipt', "
        "notes AS 'Notes' "
        "FROM expenses ORDER BY expense_date DESC LIMIT 200", m_db);
}

void DatabaseManager::loadTaxSummary(QSqlQueryModel *model, int taxYear) {
    const QString sql = QString(
                            "SELECT "
                            "  tx.platform AS 'Platform', "
                            "  tx.gross_sales AS 'Gross Sales', "
                            "  tx.refunds AS 'Refunds', "
                            "  COALESCE(cg.cogs, 0.00) AS 'COGS', "
                            "  tx.platform_fees AS 'Fees', "
                            "  tx.shipping_labels AS 'Shipping', "
                            "  tx.ad_spend AS 'Ads', "
                            "  tx.chargebacks AS 'Chargebacks', "
                            "  ROUND(tx.net_before_cogs - COALESCE(cg.cogs, 0.00), 2) AS 'Net Contribution' "
                            "FROM ( "
                            "  SELECT "
                            "    t.platform, "
                            "    ROUND(SUM(CASE WHEN t.txn_type='SALE' THEN (t.product_sales + t.shipping_credits) ELSE 0 END), 2) AS gross_sales, "
                            "    ROUND(SUM(CASE WHEN t.txn_type='REFUND' THEN t.amount ELSE 0 END), 2) AS refunds, "
                            "    ROUND(SUM(CASE WHEN t.txn_type IN ('REFERRAL_FEE','FBA_FEE','OTHER_FEE') THEN t.amount "
                            "                   WHEN t.txn_type='SALE' THEN (t.selling_fees + t.fba_fees + t.other_fees) ELSE 0 END), 2) AS platform_fees, "
                            "    ROUND(SUM(CASE WHEN t.txn_type='SHIPPING_LABEL' THEN t.amount ELSE 0 END), 2) AS shipping_labels, "
                            "    ROUND(SUM(CASE WHEN t.txn_type='AD_SPEND' THEN t.amount ELSE 0 END), 2) AS ad_spend, "
                            "    ROUND(SUM(CASE WHEN t.txn_type='CHARGEBACK' THEN t.amount ELSE 0 END), 2) AS chargebacks, "
                            "    ROUND(SUM(CASE WHEN t.txn_type NOT IN ('TAX_COLLECTED','TAX_REMITTED','PAYOUT','COGS') THEN t.amount ELSE 0 END), 2) AS net_before_cogs "
                            "  FROM transactions t "
                            "  WHERE YEAR(t.posted_at) = %1 "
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
                            "  WHERE YEAR(m.created_at) = %1 "
                            "  GROUP BY platform "
                            ") cg ON cg.platform = tx.platform "
                            "ORDER BY tx.platform").arg(taxYear);

    model->setQuery(sql, m_db);
}

