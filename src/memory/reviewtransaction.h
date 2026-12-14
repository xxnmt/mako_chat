#pragma once
#include <QSqlQuery>
#include <QSqlError>

// SQLite deferred transactions cannot reliably upgrade a read snapshot while
// another writer holds a reservation. Reserve before reading, on this connection
// only. Never replay business logic or retain the temporary timeout.
inline bool beginReviewWrite(QSqlDatabase db, QSqlError &error)
{
    QSqlQuery q(db);
    if (!q.exec("PRAGMA busy_timeout") || !q.next()) {
        error=q.lastError();
        return false;
    }
    const int previous=q.value(0).toInt();
    q.finish();
    if (!q.exec("PRAGMA busy_timeout=200")) {
        error=q.lastError();
        return false;
    }
    const bool started=q.exec("BEGIN IMMEDIATE");
    if (!started) error=q.lastError();
    if (!q.exec(QString("PRAGMA busy_timeout=%1").arg(previous))) {
        if (started) db.rollback();
        error=q.lastError();
        return false;
    }
    return started;
}
