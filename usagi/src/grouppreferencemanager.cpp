#include "grouppreferencemanager.h"
#include "logger.h"

#include <QDateTime>
#include <QHash>
#include <QPair>
#include <QQueue>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>

void GroupPreferenceManager::ensureTablesExist()
{
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid() || !db.isOpen()) {
        return;
    }

    QSqlQuery q(db);
    q.exec("CREATE TABLE IF NOT EXISTS group_preferences ("
           "higher_gid INTEGER NOT NULL,"
           "lower_gid INTEGER NOT NULL,"
           "chosen_at INTEGER,"
           "PRIMARY KEY(higher_gid, lower_gid)"
           ")");
    q.exec("CREATE INDEX IF NOT EXISTS idx_group_preferences_lower "
           "ON group_preferences(lower_gid)");
}

QList<QPair<int, int>> GroupPreferenceManager::loadEdges() const
{
    QList<QPair<int, int>> edges;
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid() || !db.isOpen()) {
        return edges;
    }
    QSqlQuery q(db);
    if (q.exec("SELECT higher_gid, lower_gid FROM group_preferences")) {
        while (q.next()) {
            edges.append(qMakePair(q.value(0).toInt(), q.value(1).toInt()));
        }
    }
    return edges;
}

bool GroupPreferenceManager::reachable(const QList<QPair<int, int>> &edges,
                                       int from, int to)
{
    if (from <= 0 || to <= 0) return false;
    if (from == to) return true;

    QHash<int, QList<int>> adjacency;
    for (const auto &edge : edges) {
        adjacency[edge.first].append(edge.second);
    }

    QSet<int> visited;
    QQueue<int> queue;
    visited.insert(from);
    queue.enqueue(from);
    while (!queue.isEmpty()) {
        int node = queue.dequeue();
        for (int next : adjacency.value(node)) {
            if (next == to) return true;
            if (!visited.contains(next)) {
                visited.insert(next);
                queue.enqueue(next);
            }
        }
    }
    return false;
}

QList<QPair<int, int>> GroupPreferenceManager::findPathEdges(
        const QList<QPair<int, int>> &edges, int from, int to)
{
    QHash<int, QList<int>> adjacency;
    for (const auto &edge : edges) {
        adjacency[edge.first].append(edge.second);
    }

    QHash<int, int> parent;
    QSet<int> visited;
    QQueue<int> queue;
    visited.insert(from);
    queue.enqueue(from);
    while (!queue.isEmpty()) {
        int node = queue.dequeue();
        for (int next : adjacency.value(node)) {
            if (visited.contains(next)) continue;
            parent[next] = node;
            if (next == to) {
                QList<QPair<int, int>> pathEdges;
                int cur = to;
                while (cur != from) {
                    int prev = parent.value(cur);
                    pathEdges.append(qMakePair(prev, cur));
                    cur = prev;
                }
                return pathEdges;
            }
            visited.insert(next);
            queue.enqueue(next);
        }
    }
    return {};
}

void GroupPreferenceManager::saveEdges(const QList<QPair<int, int>> &edges)
{
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid() || !db.isOpen()) {
        return;
    }
    if (!db.transaction()) {
        return;
    }
    QSqlQuery q(db);
    q.exec("DELETE FROM group_preferences");
    q.prepare("INSERT OR REPLACE INTO group_preferences "
              "(higher_gid, lower_gid, chosen_at) VALUES (?, ?, ?)");
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (const auto &edge : edges) {
        q.addBindValue(edge.first);
        q.addBindValue(edge.second);
        q.addBindValue(now);
        q.exec();
    }
    if (!db.commit()) {
        db.rollback();
    }
}

bool GroupPreferenceManager::recordPreference(int higherGid, int lowerGid)
{
    if (higherGid <= 0 || lowerGid <= 0 || higherGid == lowerGid) {
        return false;
    }

    ensureTablesExist();
    QList<QPair<int, int>> edges = loadEdges();

    // If the new preference is already implied, nothing to change.
    if (reachable(edges, higherGid, lowerGid)) {
        LOG(QString("GroupPreferenceManager: already implied %1 > %2")
            .arg(higherGid).arg(lowerGid));
        return true;
    }

    // Latest explicit choice wins: break any existing path lower -> higher
    // by removing the edges of one conflicting path at a time.
    int guard = 0;
    while (reachable(edges, lowerGid, higherGid) && guard++ < 100) {
        const QList<QPair<int, int>> pathEdges =
            findPathEdges(edges, lowerGid, higherGid);
        if (pathEdges.isEmpty()) break;
        for (const auto &pathEdge : pathEdges) {
            edges.removeAll(pathEdge);
        }
    }

    edges.append(qMakePair(higherGid, lowerGid));
    saveEdges(edges);
    LOG(QString("GroupPreferenceManager: recorded %1 > %2").arg(higherGid).arg(lowerGid));
    return true;
}

bool GroupPreferenceManager::isHigher(int higherGid, int lowerGid) const
{
    if (higherGid <= 0 || lowerGid <= 0 || higherGid == lowerGid) {
        return false;
    }
    return reachable(loadEdges(), higherGid, lowerGid);
}

bool GroupPreferenceManager::hasPreference(int gidA, int gidB) const
{
    if (gidA <= 0 || gidB <= 0 || gidA == gidB) {
        return false;
    }
    const auto edges = loadEdges();
    return reachable(edges, gidA, gidB) || reachable(edges, gidB, gidA);
}

QList<QPair<int, int>> GroupPreferenceManager::allPreferences() const
{
    return loadEdges();
}

void GroupPreferenceManager::clearPreferences()
{
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid() || !db.isOpen()) {
        return;
    }
    QSqlQuery q(db);
    q.exec("DELETE FROM group_preferences");
    LOG("GroupPreferenceManager: all group preferences cleared");
}
