#ifndef FINANCEREPO_H
#define FINANCEREPO_H

#include "db/databasemanager.h"
#include <QDate>
#include <QDateTime>

class FinanceRepo {
public:
    explicit FinanceRepo(DatabaseManager &db);

    bool txnExists(const QString &platform, const QString &externalTxnId);

    bool addTransaction(const QString &platform, const QString &txnType,
                        double amount, const QString &externalTxnId,
                        const QString &description,
                        const QDateTime &postedAt = QDateTime(),
                        const QString &settlementId = QString(),
                        qint64 orderId = 0);

    bool addExpense(const QDate &date, const QString &category,
                    const QString &vendor, double amount,
                    const QString &scheduleCLine, const QString &receiptRef,
                    const QString &notes);

    // In financerepo.h
    bool updateTransaction(qint64 txnId, const QString &txnType, double amount,
                           const QString &description);
    bool deleteTransaction(qint64 txnId);

    bool updateExpense(qint64 expenseId, const QDate &date, const QString &category,
                       const QString &vendor, double amount,
                       const QString &scheduleCLine, const QString &notes);
    bool deleteExpense(qint64 expenseId);


private:
    DatabaseManager &m_db;
};

#endif
