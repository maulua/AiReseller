#include "ui/uihelpers.h"
#include "db/databasemanager.h"
#include "db/inventoryrepo.h"
#include "db/financerepo.h"

#include <QCompleter>
#include <QDateEdit>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QHeaderView>
#include <QLineEdit>
#include <QMessageBox>
#include <QSpinBox>
#include <QSqlError>
#include <QSqlQuery>
#include <QVBoxLayout>

namespace UiHelpers {

QWidget* makeKpiCard(const QString &title, QLabel *&valueLabel) {
    auto *card = new QFrame;
    card->setFrameShape(QFrame::StyledPanel);
    card->setStyleSheet("QFrame { background: #ffffff; border: 1px solid #d9dee3; border-radius: 6px; padding: 8px; }");
    auto *layout = new QVBoxLayout(card);
    layout->setContentsMargins(10, 8, 10, 8);
    layout->setSpacing(4);

    auto *lblTitle = new QLabel(title);
    lblTitle->setStyleSheet("color: #5f6368; font-size: 11px; border: none; padding: 0;");
    valueLabel = new QLabel("0");
    valueLabel->setStyleSheet("color: #1f2328; font-size: 20px; font-weight: bold; border: none; padding: 0;");

    layout->addWidget(lblTitle);
    layout->addWidget(valueLabel);
    return card;
}

QTableView* makeTableView(QAbstractItemModel *model) {
    auto *tv = new QTableView;
    tv->setModel(model);
    tv->setAlternatingRowColors(true);
    tv->setSelectionBehavior(QAbstractItemView::SelectRows);
    tv->setSelectionMode(QAbstractItemView::SingleSelection);
    tv->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tv->setSortingEnabled(true);
    tv->setWordWrap(false);
    tv->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    tv->verticalHeader()->setDefaultSectionSize(26);
    tv->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    tv->horizontalHeader()->setStretchLastSection(false);
    return tv;
}

void populateSkuCombo(QComboBox *combo, const QList<QPair<QString, QString>> &items) {
    QString prev = combo->currentData(Qt::UserRole).toString();
    combo->blockSignals(true);
    combo->clear();
    combo->setEditable(true);
    combo->setInsertPolicy(QComboBox::NoInsert);
    if (auto *le = combo->lineEdit()) {
        le->setPlaceholderText("Type SKU or keyword...");
    }

    for (const auto &it : items) {
        combo->addItem(QString("%1  -  %2").arg(it.first, it.second.left(60)), it.first);
    }

    if (auto *comp = combo->completer()) {
        comp->setCompletionMode(QCompleter::PopupCompletion);
        comp->setFilterMode(Qt::MatchContains);
        comp->setCaseSensitivity(Qt::CaseInsensitive);
    }

    int idx = prev.isEmpty() ? -1 : combo->findData(prev, Qt::UserRole);
    combo->setCurrentIndex(idx);
    combo->blockSignals(false);
}

QString selectedSkuCode(QComboBox *combo) {
    if (!combo) return QString();
    QString data = combo->currentData(Qt::UserRole).toString().trimmed();
    if (!data.isEmpty()) return data;
    QString text = combo->currentText().trimmed();
    int sep = text.indexOf("  -  ");
    return (sep > 0) ? text.left(sep).trimmed() : text;
}

bool showReceiveDialog(QWidget *parent,
                       InventoryRepo &inv,
                       DatabaseManager &db,
                       const QString &skuCode,
                       const QString &title) {
    QDialog dlg(parent);
    dlg.setWindowTitle("Receive Stock - " + skuCode);
    auto *f = new QFormLayout(&dlg);

    auto *skuEdit = new QLineEdit(skuCode, &dlg);
    skuEdit->setReadOnly(true);
    auto *qtySpin = new QSpinBox(&dlg);
    qtySpin->setRange(1, 100000);
    qtySpin->setValue(1);
    auto *costSpin = new QDoubleSpinBox(&dlg);
    costSpin->setRange(0.0, 100000.0);
    costSpin->setDecimals(4);
    costSpin->setPrefix("$ ");
    auto *refEdit = new QLineEdit(&dlg);
    auto *noteEdit = new QLineEdit(&dlg);

    f->addRow("SKU:", skuEdit);
    if (!title.isEmpty()) f->addRow("Title:", new QLabel(title.left(60), &dlg));
    f->addRow("Qty Received:", qtySpin);
    f->addRow("Unit Cost:", costSpin);
    f->addRow("PO / Ref:", refEdit);
    f->addRow("Note:", noteEdit);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    f->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    if (!inv.receiveInventoryLot(skuCode, qtySpin->value(), costSpin->value(),
                                 refEdit->text().trimmed(), noteEdit->text().trimmed())) {
        QMessageBox::critical(parent, "Receive Failed", db.lastError());
        return false;
    }
    return true;
}

bool showAdjustDialog(QWidget *parent,
                      InventoryRepo &inv,
                      DatabaseManager &db,
                      const QString &skuCode,
                      const QString &title,
                      int currentQty) {
    QDialog dlg(parent);
    dlg.setWindowTitle("Adjust Stock - " + skuCode);
    auto *f = new QFormLayout(&dlg);

    auto *skuEdit = new QLineEdit(skuCode, &dlg);
    skuEdit->setReadOnly(true);
    auto *deltaSpin = new QSpinBox(&dlg);
    deltaSpin->setRange(-100000, 100000);
    deltaSpin->setValue(0);
    auto *noteEdit = new QLineEdit("Manual count adjustment", &dlg);

    f->addRow("SKU:", skuEdit);
    if (!title.isEmpty()) f->addRow("Title:", new QLabel(title.left(60), &dlg));
    f->addRow("Current On-Hand:", new QLabel(QString::number(currentQty), &dlg));
    f->addRow("Qty Delta (+ / -):", deltaSpin);
    f->addRow("Note:", noteEdit);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    f->addRow(btns);

    if (dlg.exec() != QDialog::Accepted || deltaSpin->value() == 0) return false;

    QSqlDatabase sqlDb = db.database();
    if (!sqlDb.transaction()) {
        QMessageBox::critical(parent, "Adjust Failed", sqlDb.lastError().text());
        return false;
    }

    qint64 skuId = 0;
    {
        QSqlQuery q(sqlDb);
        q.prepare("SELECT sku_id FROM internal_skus WHERE sku_code = :c LIMIT 1");
        q.bindValue(":c", skuCode);
        if (!q.exec() || !q.next()) {
            sqlDb.rollback();
            QMessageBox::critical(parent, "Adjust Failed", "SKU not found: " + skuCode);
            return false;
        }
        skuId = q.value(0).toLongLong();
        q.finish();
    }

    {
        QSqlQuery mq(sqlDb);
        mq.prepare("INSERT INTO inventory_movements (sku_id, movement_type, qty_delta, note, created_at) "
                   "VALUES (:sid, 'ADJUST', :d, :n, NOW())");
        mq.bindValue(":sid", skuId);
        mq.bindValue(":d", deltaSpin->value());
        mq.bindValue(":n", noteEdit->text().trimmed());
        if (!mq.exec()) {
            QString err = mq.lastError().text();
            sqlDb.rollback();
            QMessageBox::critical(parent, "Adjust Failed", err);
            return false;
        }
    }

    {
        QSqlQuery uq(sqlDb);
        uq.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty + :d WHERE sku_id = :sid");
        uq.bindValue(":d", deltaSpin->value());
        uq.bindValue(":sid", skuId);
        if (!uq.exec()) {
            QString err = uq.lastError().text();
            sqlDb.rollback();
            QMessageBox::critical(parent, "Adjust Failed", err);
            return false;
        }
    }

    Q_UNUSED(inv);
    if (!sqlDb.commit()) {
        sqlDb.rollback();
        QMessageBox::critical(parent, "Adjust Failed", sqlDb.lastError().text());
        return false;
    }
    return true;
}

bool showEditLotDialog(QWidget *parent,
                       InventoryRepo &inv,
                       DatabaseManager &db,
                       qint64 lotId,
                       const QString &skuCode,
                       const QString &ref,
                       double unitCost,
                       int qtyReceived) {
    QDialog dlg(parent);
    dlg.setWindowTitle(QString("Edit Lot #%1 (%2)").arg(lotId).arg(skuCode));
    auto *f = new QFormLayout(&dlg);

    auto *refEdit = new QLineEdit(ref, &dlg);
    auto *costSpin = new QDoubleSpinBox(&dlg);
    costSpin->setRange(0.0, 100000.0);
    costSpin->setDecimals(4);
    costSpin->setPrefix("$ ");
    costSpin->setValue(unitCost);
    auto *qtySpin = new QSpinBox(&dlg);
    qtySpin->setRange(1, 100000);
    qtySpin->setValue(qtyReceived);

    f->addRow("SKU:", new QLabel(skuCode, &dlg));
    f->addRow("PO / Ref:", refEdit);
    f->addRow("Unit Cost:", costSpin);
    f->addRow("Qty Received:", qtySpin);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    f->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    Q_UNUSED(inv);

    QSqlDatabase sqlDb = db.database();
    if (!sqlDb.transaction()) {
        QMessageBox::critical(parent, "Edit Lot Failed", sqlDb.lastError().text());
        return false;
    }

    int delta = qtySpin->value() - qtyReceived;
    qint64 skuId = 0;
    {
        QSqlQuery q(sqlDb);
        q.prepare("SELECT sku_id FROM inventory_lots WHERE lot_id = :lid LIMIT 1");
        q.bindValue(":lid", lotId);
        if (!q.exec() || !q.next()) {
            sqlDb.rollback();
            QMessageBox::critical(parent, "Edit Lot Failed", "Lot not found.");
            return false;
        }
        skuId = q.value(0).toLongLong();
        q.finish();
    }

    {
        QSqlQuery uq(sqlDb);
        uq.prepare("UPDATE inventory_lots "
                   "SET source_ref = :ref, unit_cost = :cost, qty_received = :q, "
                   "    qty_remaining = GREATEST(0, qty_remaining + :d) "
                   "WHERE lot_id = :lid");
        uq.bindValue(":ref", refEdit->text().trimmed());
        uq.bindValue(":cost", costSpin->value());
        uq.bindValue(":q", qtySpin->value());
        uq.bindValue(":d", delta);
        uq.bindValue(":lid", lotId);
        if (!uq.exec()) {
            QString err = uq.lastError().text();
            sqlDb.rollback();
            QMessageBox::critical(parent, "Edit Lot Failed", err);
            return false;
        }
    }

    // Keep costed SALE movements synced with corrected unit cost
    {
        QSqlQuery mq(sqlDb);
        mq.prepare("UPDATE inventory_movements SET unit_cost = :cost WHERE lot_id = :lid AND movement_type = 'SALE'");
        mq.bindValue(":cost", costSpin->value());
        mq.bindValue(":lid", lotId);
        mq.exec();
    }

    if (delta != 0) {
        QSqlQuery sq(sqlDb);
        sq.prepare("UPDATE internal_skus SET on_hand_qty = on_hand_qty + :d WHERE sku_id = :sid");
        sq.bindValue(":d", delta);
        sq.bindValue(":sid", skuId);
        if (!sq.exec()) {
            QString err = sq.lastError().text();
            sqlDb.rollback();
            QMessageBox::critical(parent, "Edit Lot Failed", err);
            return false;
        }
    }

    if (!sqlDb.commit()) {
        sqlDb.rollback();
        QMessageBox::critical(parent, "Edit Lot Failed", sqlDb.lastError().text());
        return false;
    }
    return true;
}

bool showEditOrderStatusDialog(QWidget *parent,
                               DatabaseManager &db,
                               qint64 orderId,
                               const QString &orderNum,
                               const QString &currentStatus) {
    QDialog dlg(parent);
    dlg.setWindowTitle("Order Status - " + orderNum);
    auto *f = new QFormLayout(&dlg);
    auto *cb = new QComboBox(&dlg);
    cb->addItems({"PENDING", "UNSHIPPED", "SHIPPED", "CANCELLED", "REFUNDED"});
    cb->setCurrentText(currentStatus);
    f->addRow("Status:", cb);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    f->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    QSqlQuery q(db.database());
    q.prepare("UPDATE orders SET order_status = :s WHERE order_id = :id");
    q.bindValue(":s", cb->currentText());
    q.bindValue(":id", orderId);
    if (!q.exec()) {
        QMessageBox::critical(parent, "Update Failed", q.lastError().text());
        return false;
    }
    return true;
}

bool showEditExpenseDialog(QWidget *parent,
                           FinanceRepo &finance,
                           DatabaseManager &db,
                           qint64 expenseId,
                           const QDate &date,
                           const QString &category,
                           const QString &vendor,
                           double amount,
                           const QString &schedC,
                           const QString &notes) {
    QDialog dlg(parent);
    dlg.setWindowTitle(QString("Edit Expense #%1").arg(expenseId));
    auto *f = new QFormLayout(&dlg);

    auto *dtEdit = new QDateEdit(date.isValid() ? date : QDate::currentDate(), &dlg);
    dtEdit->setCalendarPopup(true);
    auto *catBox = new QComboBox(&dlg);
    catBox->addItems({"SUPPLIES", "SOFTWARE", "POSTAGE", "STORAGE", "MILEAGE", "EQUIPMENT", "OTHER"});
    catBox->setCurrentText(category);
    auto *vendorEdit = new QLineEdit(vendor, &dlg);
    auto *amtSpin = new QDoubleSpinBox(&dlg);
    amtSpin->setRange(0.0, 1000000.0);
    amtSpin->setDecimals(2);
    amtSpin->setPrefix("$ ");
    amtSpin->setValue(amount);
    auto *scEdit = new QLineEdit(schedC, &dlg);
    auto *notesEdit = new QLineEdit(notes, &dlg);

    f->addRow("Date:", dtEdit);
    f->addRow("Category:", catBox);
    f->addRow("Vendor:", vendorEdit);
    f->addRow("Amount:", amtSpin);
    f->addRow("Schedule C:", scEdit);
    f->addRow("Notes:", notesEdit);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    QObject::connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    f->addRow(btns);

    if (dlg.exec() != QDialog::Accepted) return false;
    Q_UNUSED(finance);

    QSqlQuery q(db.database());
    q.prepare("UPDATE expenses SET expense_date = :d, category = :c, vendor = :v, "
              "amount = :a, schedule_c_line = :sc, notes = :n WHERE expense_id = :id");
    q.bindValue(":d", dtEdit->date());
    q.bindValue(":c", catBox->currentText());
    q.bindValue(":v", vendorEdit->text().trimmed());
    q.bindValue(":a", amtSpin->value());
    q.bindValue(":sc", scEdit->text().trimmed());
    q.bindValue(":n", notesEdit->text().trimmed());
    q.bindValue(":id", expenseId);
    if (!q.exec()) {
        QMessageBox::critical(parent, "Update Failed", q.lastError().text());
        return false;
    }
    return true;
}

} // namespace UiHelpers
