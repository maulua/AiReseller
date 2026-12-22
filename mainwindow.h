#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QLabel>
#include <QSpinBox>
#include <QLineEdit>
#include <QDoubleSpinBox>
#include <QComboBox>
#include <QDateEdit>
#include <QTableView>
#include <QSqlQueryModel>
#include <QSortFilterProxyModel>
#include <QTableWidget>
#include <QPoint>
#include "db/databasemanager.h"
#include "db/inventoryrepo.h"
#include "db/financerepo.h"
#include "db/orderimporter.h"

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

private slots:
    void refreshAll();
    void refreshOrderSkuList();
    void onAddSku();
    void onReceiveLot();
    void onLowStockContextMenu(const QPoint &pos);
    void onSkuContextMenu(const QPoint &pos);
    void onLotsContextMenu(const QPoint &pos);
    void onListingContextMenu(const QPoint &pos);
    void onOrdersContextMenu(const QPoint &pos);
    void onTxnContextMenu(const QPoint &pos);
    void onExpenseContextMenu(const QPoint &pos);
    void onMapListing();
    void onAddOrder();
    void onImportAmazonCsv();
    void onImportOrdersCsv();
    void onAddTransaction();
    void onAddExpense();
    void onImportSettlement();
    void onImportVeeqoShipping();
    void onRecostUncostedSales();



private:
    QWidget* buildDashboardTab();
    QWidget* buildInventoryTab();
    QWidget* buildListingsTab();
    QWidget* buildOrdersTab();
    QWidget* buildEntriesTab();
    QWidget* buildProfitLossTab();
    void onImportWalmartCsv();
    void onImportEbayCsv();


    DatabaseManager m_db;
    InventoryRepo m_inv;
    FinanceRepo m_finance;
    OrderImporter m_importer;

    QSqlQueryModel *m_lowStockModel = nullptr, *m_inventoryModel = nullptr;
    QSqlQueryModel *m_lotsModel = nullptr, *m_listingsModel = nullptr;
    QSqlQueryModel *m_ordersModel = nullptr, *m_txnModel = nullptr;
    QSqlQueryModel *m_expenseModel = nullptr, *m_taxModel = nullptr;

    QSpinBox *m_yearSpin = nullptr;
    QLabel *m_lblTotalSkus = nullptr, *m_lblLowStock = nullptr, *m_lblOrders = nullptr;
    QLabel *m_lblGrossSales = nullptr, *m_lblExpenses = nullptr, *m_lblNetProfit = nullptr;
    QLabel *m_lblPlNetSummary = nullptr;

    QTableView *m_lowStockTable = nullptr, *m_skuTable = nullptr, *m_lotsTable = nullptr;
    QTableView *m_listingsTable = nullptr, *m_ordersTable = nullptr;
    QTableView *m_txnTable = nullptr, *m_expenseTable = nullptr;

    QLineEdit *m_skuCode = nullptr, *m_skuTitle = nullptr, *m_skuBrand = nullptr, *m_skuBin = nullptr;
    QSpinBox *m_skuReorder = nullptr;

    QComboBox *m_lotSku = nullptr;
    QSpinBox *m_lotQty = nullptr;
    QDoubleSpinBox *m_lotCost = nullptr;
    QLineEdit *m_lotRef = nullptr, *m_lotNote = nullptr;

    QComboBox *m_mapPlatform = nullptr, *m_mapMasterSku = nullptr;
    QLineEdit *m_mapPlatformSku = nullptr, *m_mapExternalId = nullptr, *m_mapTitle = nullptr;
    QSpinBox *m_mapQty = nullptr;

    QComboBox *m_ordPlatform = nullptr, *m_ordPlatformSku = nullptr;
    QLineEdit *m_ordExternalId = nullptr;
    QSpinBox *m_ordQty = nullptr;
    QDoubleSpinBox *m_ordUnitPrice = nullptr, *m_ordShipping = nullptr, *m_ordTax = nullptr;

    QComboBox *m_txnPlatform = nullptr, *m_txnType = nullptr;
    QDoubleSpinBox *m_txnAmount = nullptr;
    QLineEdit *m_txnRef = nullptr, *m_txnDesc = nullptr;

    QDateEdit *m_expDate = nullptr;
    QComboBox *m_expCategory = nullptr;
    QLineEdit *m_expVendor = nullptr, *m_expSchedC = nullptr, *m_expReceipt = nullptr, *m_expNotes = nullptr;
    QDoubleSpinBox *m_expAmount = nullptr;
    QComboBox *m_txnSku = nullptr;
    QSpinBox *m_txnQty = nullptr;

    QSortFilterProxyModel *m_skuProxy = nullptr;
    QSortFilterProxyModel *m_lotsProxy = nullptr;
    QSortFilterProxyModel *m_txnProxy = nullptr;
    QDateEdit *m_plFromDate = nullptr;
    QDateEdit *m_plToDate = nullptr;
    QLineEdit *m_plSkuFilter = nullptr;
    QComboBox *m_plGroupBy = nullptr;
    QSqlQueryModel *m_plDetailModel = nullptr;
    QTableView *m_plTable = nullptr;

};

#endif
