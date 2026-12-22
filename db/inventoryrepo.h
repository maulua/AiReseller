#ifndef INVENTORYREPO_H
#define INVENTORYREPO_H

#include "db/databasemanager.h"
#include <QPair>
#include <QList>
#include <QDateTime>
class InventoryRepo {
public:
    explicit InventoryRepo(DatabaseManager &db);

    QList<QPair<QString, QString>> getMasterSkuList();

    bool addSku(const QString &skuCode, const QString &title,
                const QString &brand, const QString &binLocation,
                int reorderPoint);

    bool receiveInventoryLot(const QString &skuCode, int qtyReceived,
                             double unitCost, const QString &sourceRef,
                             const QString &note);

    bool updateInventoryLot(qint64 lotId, double newUnitCost,
                            int newQtyReceived, const QString &newSourceRef);

    bool deleteInventoryLot(qint64 lotId);

    bool adjustSkuStock(const QString &skuCode, int newOnHandQty,
                        double unitCostIfAdding, const QString &note);

    bool mapListingToSku(const QString &platform, const QString &platformSku,
                         const QString &externalId, const QString &listingTitle,
                         const QString &internalSkuCode, int componentQty);
    QList<QPair<QString, QString>> getPlatformSkuList(const QString &platform);
    // In inventoryrepo.h
    bool updateSkuDetails(const QString &skuCode, const QString &title,
                          const QString &brand, const QString &binLocation,
                          int reorderPoint);
    bool backfillShortageLot(const QString &skuCode, int qtyBought,
                             double unitCost, const QString &sourceRef,
                             int *coveredSalesOut = nullptr);

private:
    DatabaseManager &m_db;
};

#endif
