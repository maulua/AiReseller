#ifndef UIHELPERS_H
#define UIHELPERS_H

#include <QTableView>
#include <QSqlQueryModel>
#include <QGroupBox>
#include <QLabel>
#include <QComboBox>
#include <QDate>
#include <QList>
#include <QPair>
#include "db/inventoryrepo.h"
#include "db/financerepo.h"

namespace UiHelpers {
QTableView* makeTableView(QSqlQueryModel *model);
QGroupBox* makeKpiCard(const QString &title, QLabel *&valueLabel);
void populateSkuCombo(QComboBox *combo, const QList<QPair<QString, QString>> &skus);
QString selectedSkuCode(QComboBox *combo);

bool showReceiveDialog(QWidget *parent, InventoryRepo &inv, DatabaseManager &db,
                       const QString &skuCode, const QString &title);
bool showAdjustDialog(QWidget *parent, InventoryRepo &inv, DatabaseManager &db,
                      const QString &skuCode, const QString &title, int currentQty);
bool showEditSkuDialog(QWidget *parent, InventoryRepo &inv, DatabaseManager &db,
                       const QString &skuCode, const QString &title,
                       const QString &brand, const QString &bin, int reorderPt);
bool showEditLotDialog(QWidget *parent, InventoryRepo &inv, DatabaseManager &db,
                       qint64 lotId, const QString &skuCode, const QString &sourceRef,
                       double unitCost, int qtyReceived);
bool showEditOrderStatusDialog(QWidget *parent, DatabaseManager &db,
                               qint64 orderId, const QString &orderNum,
                               const QString &currentStatus);
bool showEditTxnDialog(QWidget *parent, FinanceRepo &finance, DatabaseManager &db,
                       qint64 txnId, const QString &type, double amount,
                       const QString &description);
bool showEditExpenseDialog(QWidget *parent, FinanceRepo &finance, DatabaseManager &db,
                           qint64 expId, const QDate &date, const QString &category,
                           const QString &vendor, double amount,
                           const QString &schedC, const QString &notes);
}

#endif
