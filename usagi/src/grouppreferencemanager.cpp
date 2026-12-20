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
    if (!q.exec("CREATE TABLE IF NOT EXISTS group_preferences ("
           "higher_gid INTEGER NOT NULL,"
           "lower_gid INTEGER NOT NULL,"
           "chosen_at INTEGER,"
           "PRIMARY KEY(higher_gid, lower_gid)"
           ")")) {
        LOG(QString("GroupPreferenceManager: failed to create group_preferences table: %1")
            .arg(q.lastError().text()));
    }
    if (!q.exec("CREATE INDEX IF NOT EXISTS idx_group_preferences_lower "
           "ON group_preferences(lower_gid)")) {
        LOG(QString("GroupPreferenceManager: failed to create group_preferences index: %1")
            .arg(q.lastError().text()));
    }
}

QList<QPair<int, int>> GroupPreferenceManager::loadEdges() const
{
    QList<QPair<int, int>> edges;
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid() || !db.isOpen()) {
        return edges;
    }
    QSqlQuery q(db);
    if (!q.exec("SELECT higher_gid, lower_gid FROM group_preferences")) {
        LOG(QString("GroupPreferenceManager: failed to load group_preferences: %1")
            .arg(q.lastError().text()));
        return edges;
    }
    while (q.next()) {
        edges.append(qMakePair(q.value(0).toInt(), q.value(1).toInt()));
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
        LOG(QString("GroupPreferenceManager: failed to start save transaction: %1")
            .arg(db.lastError().text()));
        return;
    }
    QSqlQuery q(db);
    if (!q.exec("DELETE FROM group_preferences")) {
        LOG(QString("GroupPreferenceManager: failed to clear group_preferences: %1")
            .arg(q.lastError().text()));
        db.rollback();
        return;
    }
    if (!q.prepare("INSERT OR REPLACE INTO group_preferences "
              "(higher_gid, lower_gid, chosen_at) VALUES (?, ?, ?)")) {
        LOG(QString("GroupPreferenceManager: failed to prepare insert: %1")
            .arg(q.lastError().text()));
        db.rollback();
        return;
    }
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (const auto &edge : edges) {
        q.addBindValue(edge.first);
        q.addBindValue(edge.second);
        q.addBindValue(now);
        if (!q.exec()) {
            LOG(QString("GroupPreferenceManager: failed to save %1 > %2: %3")
                .arg(edge.first).arg(edge.second).arg(q.lastError().text()));
            db.rollback();
            return;
        }
    }
    if (!db.commit()) {
        LOG(QString("GroupPreferenceManager: failed to commit save transaction: %1")
            .arg(db.lastError().text()));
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

bool GroupPreferenceManager::removePreference(int higherGid, int lowerGid)
{
    if (higherGid <= 0 || lowerGid <= 0) {
        return false;
    }
    QList<QPair<int, int>> edges = loadEdges();
    const int removed = edges.removeAll(qMakePair(higherGid, lowerGid));
    if (removed <= 0) {
        return false;
    }
    saveEdges(edges);
    LOG(QString("GroupPreferenceManager: removed %1 > %2")
        .arg(higherGid).arg(lowerGid));
    return true;
}

int GroupPreferenceManager::removePreferencesForGroup(int gid)
{
    if (gid <= 0) {
        return 0;
    }
    QList<QPair<int, int>> edges = loadEdges();
    const int before = edges.size();
    for (int i = edges.size() - 1; i >= 0; --i) {
        if (edges[i].first == gid || edges[i].second == gid) {
            edges.removeAt(i);
        }
    }
    const int removed = before - edges.size();
    if (removed > 0) {
        saveEdges(edges);
        LOG(QString("GroupPreferenceManager: removed %1 preference(s) for group %2")
            .arg(removed).arg(gid));
    }
    return removed;
}

QMap<int, int> GroupPreferenceManager::rankLevels() const
{
    const QList<QPair<int, int>> edges = loadEdges();
    QMap<int, int> levels;
    QHash<int, QList<int>> lowerOf;
    QHash<int, int> indegree;

    for (const auto &edge : edges) {
        const int higher = edge.first;
        const int lower = edge.second;
        if (higher <= 0 || lower <= 0 || higher == lower) {
            continue;
        }
        lowerOf[higher].append(lower);
        indegree[lower] += 1;
        if (!levels.contains(higher)) levels.insert(higher, 1);
        if (!levels.contains(lower)) levels.insert(lower, 1);
    }

    // Kahn's algorithm over the preference DAG. Edge direction is
    // higher -> lower, so sources (no higher group) are rank 1 and each
    // lower group sits one level below its highest-ranked superior.
    QList<int> queue;
    for (auto it = levels.constBegin(); it != levels.constEnd(); ++it) {
        if (indegree.value(it.key(), 0) == 0) {
            queue.append(it.key());
        }
    }
    int processed = 0;
    while (!queue.isEmpty()) {
        const int higher = queue.takeFirst();
        ++processed;
        const int higherLevel = levels.value(higher, 1);
        for (int lower : lowerOf.value(higher)) {
            levels[lower] = qMax(levels.value(lower, 1), higherLevel + 1);
            const int remaining = indegree.value(lower, 0) - 1;
            indegree[lower] = remaining;
            if (remaining == 0) {
                queue.append(lower);
            }
        }
    }

    // Defensive fallback for corrupt/cyclic data: keep unresolved nodes at
    // level 1 rather than failing to display them.
    Q_UNUSED(processed);
    return levels;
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
