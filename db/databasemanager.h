#ifndef DATABASEMANAGER_H
#define DATABASEMANAGER_H

#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlQueryModel>
#include <QSqlError>
#include <QString>
#include <QSqlRecord>

struct DashboardKpis {
    int totalSkus = 0;
    int lowStockCount = 0;
    int negativeStockCount = 0;
    int totalOrders = 0;
    double grossSales = 0.0;
    double netContribution = 0.0;
    double totalExpenses = 0.0;
    double netProfit = 0.0;
};

class DatabaseManager {
public:
    DatabaseManager();
    ~DatabaseManager();

    bool connect();
    bool isConnected() const;
    QString lastError() const;
    void setLastError(const QString &err);
    QSqlDatabase database() const;
    qint64 lastInsertedId(QSqlQuery &q);

    DashboardKpis getDashboardKpis(int taxYear);
    bool updateOrderStatus(qint64 orderId, const QString &newStatus);

    void loadLowStock(QSqlQueryModel *model);
    void loadInventory(QSqlQueryModel *model);
    void loadInventoryLots(QSqlQueryModel *model);
    void loadListings(QSqlQueryModel *model);
    void loadOrders(QSqlQueryModel *model);
    void loadTransactions(QSqlQueryModel *model);
    void loadExpenses(QSqlQueryModel *model);
    void loadTaxSummary(QSqlQueryModel *model, int taxYear);


private:
    QSqlDatabase m_db;
    QString m_lastError;
};

#endif
