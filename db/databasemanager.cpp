#include "db/databasemanager.h"
#include <QDebug>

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
    QSqlQuery q(m_db);

    if (q.exec("SELECT COUNT(*), "
               "SUM(CASE WHEN (on_hand_qty - reserved_qty) <= reorder_point THEN 1 ELSE 0 END), "
               "SUM(CASE WHEN on_hand_qty < 0 THEN 1 ELSE 0 END) "
               "FROM internal_skus WHERE is_active = 1") && q.next()) {
        k.totalSkus = q.value(0).toInt();
        k.lowStockCount = q.value(1).toInt();
        k.negativeStockCount = q.value(2).toInt();
    }

    q.prepare("SELECT COUNT(*) FROM orders WHERE YEAR(purchased_at) = :yr");
    q.bindValue(":yr", taxYear);
    if (q.exec() && q.next()) k.totalOrders = q.value(0).toInt();

    q.prepare("SELECT COALESCE(SUM(gross_sales), 0), COALESCE(SUM(net_contribution), 0) "
              "FROM v_tax_year_summary WHERE tax_year = :yr");
    q.bindValue(":yr", taxYear);
    if (q.exec() && q.next()) {
        k.grossSales = q.value(0).toDouble();
        k.netContribution = q.value(1).toDouble();
    }

    q.prepare("SELECT COALESCE(SUM(amount), 0) FROM expenses WHERE YEAR(expense_date) = :yr");
    q.bindValue(":yr", taxYear);
    if (q.exec() && q.next()) k.totalExpenses = q.value(0).toDouble();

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
        "SELECT sku_code AS 'SKU', title AS 'Title', brand AS 'Brand', "
        "bin_location AS 'Bin', on_hand_qty AS 'On Hand', "
        "reserved_qty AS 'Reserved', reorder_point AS 'Reorder Pt', "
        "is_active AS 'Active' "
        "FROM internal_skus ORDER BY (on_hand_qty < 0) DESC, sku_code ASC", m_db);
}

void DatabaseManager::loadInventoryLots(QSqlQueryModel *model) {
    model->setQuery(
        "SELECT l.lot_id AS 'Lot ID', l.received_at AS 'Received', s.sku_code AS 'SKU', "
        "l.source_ref AS 'PO / Ref', l.unit_cost AS 'Unit Cost', "
        "l.qty_received AS 'Received Qty', l.qty_remaining AS 'Remaining', "
        "(l.unit_cost * l.qty_remaining) AS 'Remaining Value' "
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
        "SELECT txn_id AS 'Txn ID', posted_at AS 'Date', platform AS 'Platform', "
        "txn_type AS 'Type', amount AS 'Amount', "
        "external_txn_id AS 'Ref ID', description AS 'Description' "
        "FROM transactions ORDER BY posted_at DESC LIMIT 300", m_db);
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
    QSqlQuery q(m_db);
    q.prepare(
        "SELECT platform AS 'Platform', gross_sales AS 'Gross Sales', "
        "refunds AS 'Refunds', cogs AS 'COGS', "
        "platform_fees AS 'Fees', shipping_labels AS 'Shipping', "
        "ad_spend AS 'Ads', chargebacks AS 'Chargebacks', "
        "net_contribution AS 'Net Contribution' "
        "FROM v_tax_year_summary WHERE tax_year = :yr");
    q.bindValue(":yr", taxYear);
    if (q.exec()) model->setQuery(std::move(q));
}
