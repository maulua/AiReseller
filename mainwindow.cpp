#include "mainwindow.h"
#include "ui/uihelpers.h"
#include <QTabWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QPushButton>
#include <QMessageBox>
#include <QDate>
#include <QStatusBar>
#include <QMenu>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent), m_inv(m_db), m_finance(m_db), m_importer(m_db, m_finance) {
    setWindowTitle("AiReseller - Inventory & Finance Manager (aidb)");
    resize(1300, 790);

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
    } else {
        QMessageBox::critical(this, "Database Error", "Could not connect to aidb:\n" + m_db.lastError());
    }
}

MainWindow::~MainWindow() = default;

QWidget* MainWindow::buildDashboardTab() {
    auto *w = new QWidget;
    auto *layout = new QVBoxLayout(w);

    auto *top = new QHBoxLayout;
    top->addWidget(new QLabel("Tax Year:"));
    m_yearSpin = new QSpinBox; m_yearSpin->setRange(2020, 2035); m_yearSpin->setValue(QDate::currentDate().year());
    top->addWidget(m_yearSpin);

    auto *btnRefresh = new QPushButton("Refresh Data");
    connect(btnRefresh, &QPushButton::clicked, this, &MainWindow::refreshAll);
    connect(m_yearSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::refreshAll);
    top->addWidget(btnRefresh);

    auto *btnAmz = new QPushButton("Import Amazon Transaction CSV...");
    connect(btnAmz, &QPushButton::clicked, this, &MainWindow::onImportAmazonCsv);
    top->addWidget(btnAmz);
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
    auto *sf = new QFormLayout(skuBox);
    m_skuCode = new QLineEdit; m_skuTitle = new QLineEdit;
    m_skuBrand = new QLineEdit; m_skuBin = new QLineEdit;
    m_skuReorder = new QSpinBox; m_skuReorder->setRange(0, 10000); m_skuReorder->setValue(5);
    auto *btnSku = new QPushButton("Add SKU");
    connect(btnSku, &QPushButton::clicked, this, &MainWindow::onAddSku);
    sf->addRow("SKU Code:", m_skuCode); sf->addRow("Title:", m_skuTitle);
    sf->addRow("Brand:", m_skuBrand); sf->addRow("Bin:", m_skuBin);
    sf->addRow("Reorder Pt:", m_skuReorder); sf->addRow("", btnSku);
    forms->addWidget(skuBox);

    auto *lotBox = new QGroupBox("Receive Inventory Stock (FIFO Lot)");
    auto *lf = new QFormLayout(lotBox);
    m_lotSku = new QComboBox; m_lotSku->setMinimumWidth(280);
    m_lotQty = new QSpinBox; m_lotQty->setRange(1, 100000);
    m_lotCost = new QDoubleSpinBox; m_lotCost->setRange(0, 100000); m_lotCost->setDecimals(2); m_lotCost->setPrefix("$ ");
    m_lotRef = new QLineEdit; m_lotNote = new QLineEdit;
    auto *btnLot = new QPushButton("Receive Stock");
    connect(btnLot, &QPushButton::clicked, this, &MainWindow::onReceiveLot);
    lf->addRow("Master SKU:", m_lotSku); lf->addRow("Qty Received:", m_lotQty);
    lf->addRow("Unit Cost:", m_lotCost); lf->addRow("PO / Ref:", m_lotRef);
    lf->addRow("Note:", m_lotNote); lf->addRow("", btnLot);
    forms->addWidget(lotBox);
    layout->addLayout(forms);

    auto *tables = new QHBoxLayout;
    auto *sb = new QGroupBox("Master SKUs (Right-click: Receive / Adjust / Edit Details)");
    auto *sl = new QVBoxLayout(sb);
    m_skuTable = UiHelpers::makeTableView(m_inventoryModel);
    m_skuTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_skuTable, &QTableView::customContextMenuRequested, this, &MainWindow::onSkuContextMenu);
    sl->addWidget(m_skuTable);
    tables->addWidget(sb);

    auto *lb = new QGroupBox("Inbound Stock Lots (Right-click: Edit Cost/Qty or Delete)");
    auto *ll = new QVBoxLayout(lb);
    m_lotsTable = UiHelpers::makeTableView(m_lotsModel);
    m_lotsTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_lotsTable, &QTableView::customContextMenuRequested, this, &MainWindow::onLotsContextMenu);
    ll->addWidget(m_lotsTable);
    tables->addWidget(lb);

    layout->addLayout(tables, 1);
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
    m_txnType = new QComboBox; m_txnType->addItems({"SALE", "REFUND", "FEE", "SHIPPING_LABEL", "AD_SPEND", "CHARGEBACK"});
    m_txnAmount = new QDoubleSpinBox; m_txnAmount->setRange(-1000000, 1000000); m_txnAmount->setDecimals(2); m_txnAmount->setPrefix("$ ");
    m_txnRef = new QLineEdit; m_txnDesc = new QLineEdit;
    auto *bt = new QPushButton("Save Transaction");
    connect(bt, &QPushButton::clicked, this, &MainWindow::onAddTransaction);
    tf->addRow("Platform:", m_txnPlatform); tf->addRow("Type:", m_txnType);
    tf->addRow("Amount:", m_txnAmount); tf->addRow("Ref ID:", m_txnRef);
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
    m_txnTable = UiHelpers::makeTableView(m_txnModel);
    m_txnTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_txnTable, &QTableView::customContextMenuRequested, this, &MainWindow::onTxnContextMenu);
    l1->addWidget(m_txnTable);
    tables->addWidget(g1);

    auto *g2 = new QGroupBox("Recent Expenses (Right-click: Edit / Delete)");
    auto *l2 = new QVBoxLayout(g2);
    m_expenseTable = UiHelpers::makeTableView(m_expenseModel);
    m_expenseTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_expenseTable, &QTableView::customContextMenuRequested, this, &MainWindow::onExpenseContextMenu);
    l2->addWidget(m_expenseTable);
    tables->addWidget(g2);
    layout->addLayout(tables, 1);
    return w;
}

QWidget* MainWindow::buildProfitLossTab() {
    auto *w = new QWidget;
    auto *layout = new QVBoxLayout(w);
    m_lblPlNetSummary = new QLabel("Net Profit Summary");
    QFont f = m_lblPlNetSummary->font(); f.setPointSize(13); f.setBold(true);
    m_lblPlNetSummary->setFont(f);
    layout->addWidget(m_lblPlNetSummary);
    layout->addWidget(UiHelpers::makeTableView(m_taxModel), 1);
    return w;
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
    refreshOrderSkuList();

    m_db.loadLowStock(m_lowStockModel);
    m_db.loadInventory(m_inventoryModel);
    m_db.loadInventoryLots(m_lotsModel);
    m_db.loadListings(m_listingsModel);
    m_db.loadOrders(m_ordersModel);
    m_db.loadTransactions(m_txnModel);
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
        m_lotRef->clear(); m_lotNote->clear(); refreshAll();
    } else QMessageBox::critical(this, "Receive Failed", m_db.lastError());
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
    QString sku = m_inventoryModel->index(r, 0).data().toString();
    QString title = m_inventoryModel->index(r, 1).data().toString();
    QString brand = m_inventoryModel->index(r, 2).data().toString();
    QString bin = m_inventoryModel->index(r, 3).data().toString();
    int qty = m_inventoryModel->index(r, 4).data().toInt();
    int rp = m_inventoryModel->index(r, 6).data().toInt();

    QMenu menu(this);
    QAction *aRec = menu.addAction("Receive Inventory (New Cost Lot)...");
    QAction *aAdj = menu.addAction("Adjust / Fix Stock Count...");
    QAction *aEdit = menu.addAction("Edit SKU Details (Title/Brand/Bin/Reorder)...");
    QAction *pick = menu.exec(m_skuTable->viewport()->mapToGlobal(pos));
    if (pick == aRec && UiHelpers::showReceiveDialog(this, m_inv, m_db, sku, title)) refreshAll();
    else if (pick == aAdj && UiHelpers::showAdjustDialog(this, m_inv, m_db, sku, title, qty)) refreshAll();
    else if (pick == aEdit && UiHelpers::showEditSkuDialog(this, m_inv, m_db, sku, title, brand, bin, rp)) refreshAll();
}

void MainWindow::onLotsContextMenu(const QPoint &pos) {
    QModelIndex idx = m_lotsTable->indexAt(pos);
    if (!idx.isValid()) return;
    int r = idx.row();
    qint64 lotId = m_lotsModel->index(r, 0).data().toLongLong();
    QString sku = m_lotsModel->index(r, 2).data().toString();
    QString ref = m_lotsModel->index(r, 3).data().toString();
    double cost = m_lotsModel->index(r, 4).data().toDouble();
    int qrec = m_lotsModel->index(r, 5).data().toInt();

    QMenu menu(this);
    QAction *aEdit = menu.addAction(QString("Edit Lot #%1 (Cost / Qty / PO)...").arg(lotId));
    QAction *aDel = menu.addAction(QString("Delete Lot #%1...").arg(lotId));
    QAction *pick = menu.exec(m_lotsTable->viewport()->mapToGlobal(pos));
    if (pick == aEdit) {
        if (UiHelpers::showEditLotDialog(this, m_inv, m_db, lotId, sku, ref, cost, qrec)) refreshAll();
    } else if (pick == aDel) {
        if (QMessageBox::question(this, "Confirm Delete", QString("Delete Lot #%1 for %2?").arg(lotId).arg(sku)) == QMessageBox::Yes) {
            if (m_inv.deleteInventoryLot(lotId)) refreshAll();
            else QMessageBox::critical(this, "Delete Failed", m_db.lastError());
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
    QString orderNum = m_ordersModel->index(r, 3).data().toString();
    QString status = m_ordersModel->index(r, 9).data().toString();

    QMenu menu(this);
    QAction *aStat = menu.addAction("Change Order Status...");
    QAction *pick = menu.exec(m_ordersTable->viewport()->mapToGlobal(pos));
    if (pick == aStat && UiHelpers::showEditOrderStatusDialog(this, m_db, orderId, orderNum, status)) refreshAll();
}

void MainWindow::onTxnContextMenu(const QPoint &pos) {
    QModelIndex idx = m_txnTable->indexAt(pos);
    if (!idx.isValid()) return;
    int r = idx.row();
    qint64 id = m_txnModel->index(r, 0).data().toLongLong();
    QString type = m_txnModel->index(r, 3).data().toString();
    double amt = m_txnModel->index(r, 4).data().toDouble();
    QString desc = m_txnModel->index(r, 6).data().toString();

    QMenu menu(this);
    QAction *aEdit = menu.addAction(QString("Edit Transaction #%1...").arg(id));
    QAction *aDel = menu.addAction(QString("Delete Transaction #%1...").arg(id));
    QAction *pick = menu.exec(m_txnTable->viewport()->mapToGlobal(pos));
    if (pick == aEdit && UiHelpers::showEditTxnDialog(this, m_finance, m_db, id, type, amt, desc)) refreshAll();
    else if (pick == aDel && QMessageBox::question(this, "Confirm Delete", QString("Delete Transaction #%1?").arg(id)) == QMessageBox::Yes) {
        if (m_finance.deleteTransaction(id)) refreshAll();
        else QMessageBox::critical(this, "Delete Failed", m_db.lastError());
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
    if (m_finance.addTransaction(m_txnPlatform->currentText(), m_txnType->currentText(),
                                 m_txnAmount->value(), m_txnRef->text(), m_txnDesc->text())) {
        m_txnRef->clear(); m_txnDesc->clear(); refreshAll();
    } else QMessageBox::critical(this, "Transaction Failed", m_db.lastError());
}

void MainWindow::onAddExpense() {
    if (m_finance.addExpense(m_expDate->date(), m_expCategory->currentText(), m_expVendor->text(),
                             m_expAmount->value(), m_expSchedC->text(), m_expReceipt->text(), m_expNotes->text())) {
        m_expVendor->clear(); m_expSchedC->clear(); m_expReceipt->clear(); m_expNotes->clear(); refreshAll();
    } else QMessageBox::critical(this, "Expense Failed", m_db.lastError());
}
