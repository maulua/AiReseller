#include "db/financerepo.h"
#include <QVariant>

FinanceRepo::FinanceRepo(DatabaseManager &db) : m_db(db) {}

bool FinanceRepo::txnExists(const QString &platform, const QString &externalTxnId) {
    if (externalTxnId.trimmed().isEmpty()) return false;
    QSqlQuery q(m_db.database());
    q.prepare("SELECT 1 FROM transactions WHERE platform = :p AND external_txn_id = :eid LIMIT 1");
    q.bindValue(":p", platform);
    q.bindValue(":eid", externalTxnId.trimmed());
    return q.exec() && q.next();
}

bool FinanceRepo::addTransaction(const QString &platform, const QString &txnType,
                                 double amount, const QString &externalTxnId,
                                 const QString &description,
                                 const QDateTime &postedAt,
                                 const QString &settlementId,
                                 qint64 orderId) {
    QSqlQuery q(m_db.database());
    q.prepare("INSERT INTO transactions "
              "(platform, txn_type, amount, external_txn_id, settlement_id, order_id, description, posted_at) "
              "VALUES (:plat, :type, :amt, :ref, :sid, :oid, :desc, :dt)");
    q.bindValue(":plat", platform);
    q.bindValue(":type", txnType);
    q.bindValue(":amt", amount);
    q.bindValue(":ref", externalTxnId.trimmed());
    q.bindValue(":sid", settlementId.trimmed());
    q.bindValue(":oid", orderId > 0 ? QVariant(orderId) : QVariant());
    q.bindValue(":desc", description.trimmed().left(250));
    q.bindValue(":dt", postedAt.isValid() ? postedAt : QDateTime::currentDateTime());
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); return false; }
    return true;
}

bool FinanceRepo::addExpense(const QDate &date, const QString &category,
                             const QString &vendor, double amount,
                             const QString &scheduleCLine, const QString &receiptRef,
                             const QString &notes) {
    QSqlQuery q(m_db.database());
    q.prepare("INSERT INTO expenses (expense_date, category, vendor, amount, schedule_c_line, receipt_ref, notes) "
              "VALUES (:dt, :cat, :vendor, :amt, :line, :ref, :notes)");
    q.bindValue(":dt", date);
    q.bindValue(":cat", category);
    q.bindValue(":vendor", vendor.trimmed());
    q.bindValue(":amt", amount);
    q.bindValue(":line", scheduleCLine.trimmed());
    q.bindValue(":ref", receiptRef.trimmed());
    q.bindValue(":notes", notes.trimmed());
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); return false; }
    return true;
}

// In financerepo.cpp
bool FinanceRepo::updateTransaction(qint64 txnId, const QString &txnType, double amount,
                                    const QString &description) {
    QSqlQuery q(m_db.database());
    q.prepare("UPDATE transactions SET txn_type = :t, amount = :a, description = :d "
              "WHERE txn_id = :id");
    q.bindValue(":t", txnType);
    q.bindValue(":a", amount);
    q.bindValue(":d", description.trimmed().left(250));
    q.bindValue(":id", txnId);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); return false; }
    return true;
}

bool FinanceRepo::deleteTransaction(qint64 txnId) {
    QSqlQuery q(m_db.database());
    q.prepare("DELETE FROM transactions WHERE txn_id = :id");
    q.bindValue(":id", txnId);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); return false; }
    return true;
}

bool FinanceRepo::updateExpense(qint64 expenseId, const QDate &date, const QString &category,
                                const QString &vendor, double amount,
                                const QString &scheduleCLine, const QString &notes) {
    QSqlQuery q(m_db.database());
    q.prepare("UPDATE expenses SET expense_date = :dt, category = :c, vendor = :v, "
              "amount = :a, schedule_c_line = :s, notes = :n WHERE expense_id = :id");
    q.bindValue(":dt", date);
    q.bindValue(":c", category);
    q.bindValue(":v", vendor.trimmed());
    q.bindValue(":a", amount);
    q.bindValue(":s", scheduleCLine.trimmed());
    q.bindValue(":n", notes.trimmed());
    q.bindValue(":id", expenseId);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); return false; }
    return true;
}

bool FinanceRepo::deleteExpense(qint64 expenseId) {
    QSqlQuery q(m_db.database());
    q.prepare("DELETE FROM expenses WHERE expense_id = :id");
    q.bindValue(":id", expenseId);
    if (!q.exec()) { m_db.setLastError(q.lastError().text()); return false; }
    return true;
}
