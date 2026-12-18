#include "ui/uihelpers.h"
#include <QVBoxLayout>
#include <QFormLayout>
#include <QHeaderView>
#include <QAbstractItemView>
#include <QStandardItemModel>
#include <QCompleter>
#include <QDialog>
#include <QDialogButtonBox>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <QLineEdit>
#include <QDateEdit>
#include <QMessageBox>

namespace UiHelpers {

QTableView* makeTableView(QSqlQueryModel *model) {
    auto *view = new QTableView;
    view->setModel(model);
    view->setAlternatingRowColors(true);
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    view->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    return view;
}

QGroupBox* makeKpiCard(const QString &title, QLabel *&valueLabel) {
    auto *box = new QGroupBox(title);
    auto *layout = new QVBoxLayout(box);
    valueLabel = new QLabel("0");
    QFont f = valueLabel->font();
    f.setPointSize(16);
    f.setBold(true);
    valueLabel->setFont(f);
    valueLabel->setAlignment(Qt::AlignCenter);
    layout->addWidget(valueLabel);
    return box;
}

void populateSkuCombo(QComboBox *combo, const QList<QPair<QString, QString>> &skus) {
    QString prevCode = selectedSkuCode(combo);

    auto *srcModel = combo->findChild<QStandardItemModel*>("skuSrcModel");
    if (!srcModel) {
        srcModel = new QStandardItemModel(combo);
        srcModel->setObjectName("skuSrcModel");

        combo->setModel(srcModel);
        combo->setEditable(true);
        combo->setInsertPolicy(QComboBox::NoInsert);
        combo->view()->setMinimumWidth(480);

        auto *comp = new QCompleter(srcModel, combo);
        comp->setFilterMode(Qt::MatchContains);
        comp->setCaseSensitivity(Qt::CaseInsensitive);
        comp->setCompletionMode(QCompleter::PopupCompletion);
        comp->setMaxVisibleItems(15);
        comp->popup()->setMinimumWidth(480);
        combo->setCompleter(comp);

        if (combo->lineEdit()) {
            combo->lineEdit()->setPlaceholderText("Type SKU or keyword (e.g. 40958)...");
            combo->lineEdit()->setClearButtonEnabled(true);
        }
    }

    combo->blockSignals(true);
    srcModel->clear();
    for (const auto &p : skus) {
        auto *item = new QStandardItem(QString("%1  -  %2").arg(p.first, p.second.left(70)));
        item->setData(p.first, Qt::UserRole);
        srcModel->appendRow(item);
    }

    int idx = combo->findData(prevCode, Qt::UserRole);
    if (idx >= 0) combo->setCurrentIndex(idx);
    else { combo->setCurrentIndex(-1); combo->clearEditText(); }
    combo->blockSignals(false);
}

QString selectedSkuCode(QComboBox *combo) {
    QString code = combo->currentData(Qt::UserRole).toString().trimmed();
    if (!code.isEmpty()) return code;
    int idx = combo->findText(combo->currentText());
    if (idx >= 0) return combo->itemData(idx, Qt::UserRole).toString().trimmed();
    return combo->currentText().section("  -  ", 0, 0).trimmed();
}

bool showReceiveDialog(QWidget *parent, InventoryRepo &inv, DatabaseManager &db,
                       const QString &skuCode, const QString &title) {
    QDialog dlg(parent);
    dlg.setWindowTitle("Receive Inventory - " + skuCode);
    auto *form = new QFormLayout(&dlg);
    form->addRow("SKU:", new QLabel(skuCode + "  (" + title.left(50) + ")"));

    auto *qtySpin = new QSpinBox(&dlg); qtySpin->setRange(1, 100000); qtySpin->setValue(1);
    auto *costSpin = new QDoubleSpinBox(&dlg); costSpin->setRange(0, 100000); costSpin->setDecimals(2); costSpin->setPrefix("$ ");
    auto *refEdit = new QLineEdit(&dlg);
    auto *noteEdit = new QLineEdit(&dlg);

    form->addRow("Qty Received:", qtySpin); form->addRow("Unit Cost:", costSpin);
    form->addRow("Source Ref / PO:", refEdit); form->addRow("Note:", noteEdit);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    if (!inv.receiveInventoryLot(skuCode, qtySpin->value(), costSpin->value(), refEdit->text(), noteEdit->text())) {
        QMessageBox::critical(parent, "Receive Failed", db.lastError());
        return false;
    }
    return true;
}

bool showAdjustDialog(QWidget *parent, InventoryRepo &inv, DatabaseManager &db,
                      const QString &skuCode, const QString &title, int currentQty) {
    QDialog dlg(parent);
    dlg.setWindowTitle("Adjust / Fix Stock - " + skuCode);
    auto *form = new QFormLayout(&dlg);
    form->addRow("SKU:", new QLabel(skuCode + "  (" + title.left(50) + ")"));
    form->addRow("Current On Hand:", new QLabel(QString::number(currentQty)));

    auto *qtySpin = new QSpinBox(&dlg); qtySpin->setRange(-100000, 100000); qtySpin->setValue(currentQty < 0 ? 0 : currentQty);
    auto *costSpin = new QDoubleSpinBox(&dlg); costSpin->setRange(0, 100000); costSpin->setDecimals(2); costSpin->setPrefix("$ ");
    auto *noteEdit = new QLineEdit(&dlg); noteEdit->setPlaceholderText("e.g., Physical recount");

    form->addRow("New On Hand Qty:", qtySpin); form->addRow("Unit Cost (if adding):", costSpin);
    form->addRow("Reason / Note:", noteEdit);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    if (!inv.adjustSkuStock(skuCode, qtySpin->value(), costSpin->value(), noteEdit->text())) {
        QMessageBox::critical(parent, "Adjust Failed", db.lastError());
        return false;
    }
    return true;
}

bool showEditSkuDialog(QWidget *parent, InventoryRepo &inv, DatabaseManager &db,
                       const QString &skuCode, const QString &title,
                       const QString &brand, const QString &bin, int reorderPt) {
    QDialog dlg(parent);
    dlg.setWindowTitle("Edit SKU Details - " + skuCode);
    auto *form = new QFormLayout(&dlg);
    auto *tEdit = new QLineEdit(title, &dlg); tEdit->setMinimumWidth(320);
    auto *bEdit = new QLineEdit(brand, &dlg);
    auto *binEdit = new QLineEdit(bin, &dlg);
    auto *rpSpin = new QSpinBox(&dlg); rpSpin->setRange(0, 10000); rpSpin->setValue(reorderPt);

    form->addRow("Title:", tEdit); form->addRow("Brand:", bEdit);
    form->addRow("Bin Location:", binEdit); form->addRow("Reorder Pt:", rpSpin);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    if (!inv.updateSkuDetails(skuCode, tEdit->text(), bEdit->text(), binEdit->text(), rpSpin->value())) {
        QMessageBox::critical(parent, "Update SKU Failed", db.lastError());
        return false;
    }
    return true;
}

bool showEditLotDialog(QWidget *parent, InventoryRepo &inv, DatabaseManager &db,
                       qint64 lotId, const QString &skuCode, const QString &sourceRef,
                       double unitCost, int qtyReceived) {
    QDialog dlg(parent);
    dlg.setWindowTitle(QString("Edit Stock Lot #%1 (%2)").arg(lotId).arg(skuCode));
    auto *form = new QFormLayout(&dlg);

    auto *costSpin = new QDoubleSpinBox(&dlg); costSpin->setRange(0, 100000); costSpin->setDecimals(2); costSpin->setPrefix("$ "); costSpin->setValue(unitCost);
    auto *qtySpin = new QSpinBox(&dlg); qtySpin->setRange(0, 100000); qtySpin->setValue(qtyReceived);
    auto *refEdit = new QLineEdit(sourceRef, &dlg);

    form->addRow("Unit Cost:", costSpin); form->addRow("Qty Received:", qtySpin); form->addRow("PO / Ref:", refEdit);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    if (!inv.updateInventoryLot(lotId, costSpin->value(), qtySpin->value(), refEdit->text())) {
        QMessageBox::critical(parent, "Edit Lot Failed", db.lastError());
        return false;
    }
    return true;
}

bool showEditOrderStatusDialog(QWidget *parent, DatabaseManager &db,
                               qint64 orderId, const QString &orderNum,
                               const QString &currentStatus) {
    QDialog dlg(parent);
    dlg.setWindowTitle("Edit Order Status - " + orderNum);
    auto *form = new QFormLayout(&dlg);
    auto *statusBox = new QComboBox(&dlg);
    statusBox->addItems({"PENDING", "UNSHIPPED", "SHIPPED", "CANCELLED", "REFUNDED"});
    statusBox->setCurrentText(currentStatus);
    form->addRow("Status:", statusBox);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    if (!db.updateOrderStatus(orderId, statusBox->currentText())) {
        QMessageBox::critical(parent, "Update Order Failed", db.lastError());
        return false;
    }
    return true;
}

bool showEditTxnDialog(QWidget *parent, FinanceRepo &finance, DatabaseManager &db,
                       qint64 txnId, const QString &type, double amount,
                       const QString &description) {
    QDialog dlg(parent);
    dlg.setWindowTitle(QString("Edit Transaction #%1").arg(txnId));
    auto *form = new QFormLayout(&dlg);
    auto *typeBox = new QComboBox(&dlg);
    typeBox->addItems({"SALE", "REFUND", "FEE", "SHIPPING_LABEL", "AD_SPEND", "CHARGEBACK"});
    typeBox->setCurrentText(type);
    auto *amtSpin = new QDoubleSpinBox(&dlg); amtSpin->setRange(-1000000, 1000000); amtSpin->setDecimals(2); amtSpin->setPrefix("$ "); amtSpin->setValue(amount);
    auto *descEdit = new QLineEdit(description, &dlg); descEdit->setMinimumWidth(300);

    form->addRow("Type:", typeBox); form->addRow("Amount:", amtSpin); form->addRow("Description:", descEdit);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    if (!finance.updateTransaction(txnId, typeBox->currentText(), amtSpin->value(), descEdit->text())) {
        QMessageBox::critical(parent, "Update Transaction Failed", db.lastError());
        return false;
    }
    return true;
}

bool showEditExpenseDialog(QWidget *parent, FinanceRepo &finance, DatabaseManager &db,
                           qint64 expId, const QDate &date, const QString &category,
                           const QString &vendor, double amount,
                           const QString &schedC, const QString &notes) {
    QDialog dlg(parent);
    dlg.setWindowTitle(QString("Edit Expense #%1").arg(expId));
    auto *form = new QFormLayout(&dlg);
    auto *dtEdit = new QDateEdit(date, &dlg); dtEdit->setCalendarPopup(true);
    auto *catBox = new QComboBox(&dlg); catBox->addItems({"SUPPLIES", "SOFTWARE", "POSTAGE", "STORAGE", "MILEAGE", "EQUIPMENT", "OTHER"}); catBox->setCurrentText(category);
    auto *vEdit = new QLineEdit(vendor, &dlg);
    auto *amtSpin = new QDoubleSpinBox(&dlg); amtSpin->setRange(0, 1000000); amtSpin->setDecimals(2); amtSpin->setPrefix("$ "); amtSpin->setValue(amount);
    auto *scEdit = new QLineEdit(schedC, &dlg);
    auto *nEdit = new QLineEdit(notes, &dlg);

    form->addRow("Date:", dtEdit); form->addRow("Category:", catBox); form->addRow("Vendor:", vEdit);
    form->addRow("Amount:", amtSpin); form->addRow("Schedule C:", scEdit); form->addRow("Notes:", nEdit);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    if (!finance.updateExpense(expId, dtEdit->date(), catBox->currentText(), vEdit->text(), amtSpin->value(), scEdit->text(), nEdit->text())) {
        QMessageBox::critical(parent, "Update Expense Failed", db.lastError());
        return false;
    }
    return true;
}

}
