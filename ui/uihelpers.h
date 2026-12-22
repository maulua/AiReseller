#pragma once

#include <QAbstractItemModel>
#include <QComboBox>
#include <QDate>
#include <QLabel>
#include <QList>
#include <QPair>
#include <QString>
#include <QTableView>
#include <QWidget>

class DatabaseManager;
class InventoryRepo;
class FinanceRepo;

namespace UiHelpers {

QWidget* makeKpiCard(const QString &title, QLabel *&valueLabel);
QTableView* makeTableView(QAbstractItemModel *model);

void populateSkuCombo(QComboBox *combo, const QList<QPair<QString, QString>> &items);
QString selectedSkuCode(QComboBox *combo);

bool showReceiveDialog(QWidget *parent,
                       InventoryRepo &inv,
                       DatabaseManager &db,
                       const QString &skuCode,
                       const QString &title);

bool showAdjustDialog(QWidget *parent,
                      InventoryRepo &inv,
                      DatabaseManager &db,
                      const QString &skuCode,
                      const QString &title,
                      int currentQty);

bool showEditLotDialog(QWidget *parent,
                       InventoryRepo &inv,
                       DatabaseManager &db,
                       qint64 lotId,
                       const QString &skuCode,
                       const QString &ref,
                       double unitCost,
                       int qtyReceived);

bool showEditOrderStatusDialog(QWidget *parent,
                               DatabaseManager &db,
                               qint64 orderId,
                               const QString &orderNum,
                               const QString &currentStatus);

bool showEditExpenseDialog(QWidget *parent,
                           FinanceRepo &finance,
                           DatabaseManager &db,
                           qint64 expenseId,
                           const QDate &date,
                           const QString &category,
                           const QString &vendor,
                           double amount,
                           const QString &schedC,
                           const QString &notes);

} // namespace UiHelpers
