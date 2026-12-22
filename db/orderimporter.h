#ifndef ORDERIMPORTER_H
#define ORDERIMPORTER_H

#include "db/databasemanager.h"
#include "db/financerepo.h"
#include <QDateTime>

struct AmazonImportResult {
    int ordersImported = 0;
    int txnsImported = 0;
    int skusAutoCreated = 0;
    int negativeStockHits = 0;
    int skippedDuplicates = 0;
    int skippedTransfers = 0;
    int failedRows = 0;
    QString log;
};

class OrderImporter {
public:
    OrderImporter(DatabaseManager &db, FinanceRepo &finance);

    bool addOrderWithFifoDeduction(const QString &platform,
                                   const QString &externalOrderId,
                                   const QString &platformSku,
                                   int qtyOrdered, double unitPrice,
                                   double shippingPaid, double taxCollected,
                                   const QDateTime &purchasedAt = QDateTime(),
                                   const QString &settlementId = QString(),
                                   double sellingFees = 0.0,
                                   double fbaFees = 0.0,
                                   double otherFees = 0.0,
                                   double taxWithheld = 0.0,
                                   bool autoCreateMissingSku = true,
                                   const QString &autoTitle = QString(),
                                   bool *outAutoCreated = nullptr,
                                   bool *outWentNegative = nullptr);

    AmazonImportResult importAmazonUnifiedCsv(const QString &filePath,
                                              bool autoCreateMissingSkus = true);
    int importOrdersCsv(const QString &filePath, int &failedCount, QString &errorLog);
    bool deleteOrderAndRevert(qint64 orderId);
    bool importAmazonSettlementTsv(const QString &filePath,
                                   int *insertedOut = nullptr,
                                   int *skippedOut = nullptr,
                                   double *expectedPayoutOut = nullptr,
                                   double *importedNetOut = nullptr);

private:
    static QStringList parseCsvLine(const QString &line);
    static QDateTime parseAmazonDateTime(const QString &raw);
    static double parseMoney(const QString &raw);

    DatabaseManager &m_db;
    FinanceRepo &m_finance;
};

#endif
