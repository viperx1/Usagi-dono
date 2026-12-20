#ifndef GROUPPREFERENCEMANAGER_H
#define GROUPPREFERENCEMANAGER_H

#include <QList>
#include <QMap>
#include <QPair>
#include <QString>

/**
 * @brief Stores explicit pairwise group preferences (Group A > Group B).
 *
 * These are user-authored preferences, not learned factor weights. They are
 * kept in a separate table so resetting learned weights does not erase them.
 * Preferences are interpreted transitively (A > B and B > C implies A > C).
 */
class GroupPreferenceManager
{
public:
    GroupPreferenceManager() = default;

    void ensureTablesExist();

    /// Record that higherGid is preferred over lowerGid.
    /// Returns false if either gid is invalid or they are equal.
    bool recordPreference(int higherGid, int lowerGid);

    /// True if a recorded preference (directly or transitively) places
    /// higherGid above lowerGid.
    bool isHigher(int higherGid, int lowerGid) const;

    /// True if either direction is recorded between the two groups.
    bool hasPreference(int gidA, int gidB) const;

    /// All recorded direct preference edges.
    QList<QPair<int, int>> allPreferences() const;

    /// Remove one direct preference edge. Returns true if it existed.
    bool removePreference(int higherGid, int lowerGid);

    /// Remove all direct preference edges involving gid.
    /// Returns the number of edges removed.
    int removePreferencesForGroup(int gid);

    /// Resolved ranking levels: gid -> level (1 = highest).
    /// Groups with no higher-ranked group are level 1; ties share a level.
    QMap<int, int> rankLevels() const;

    /// Remove all recorded group preferences.
    void clearPreferences();

private:
    QList<QPair<int, int>> loadEdges() const;
    static bool reachable(const QList<QPair<int, int>> &edges, int from, int to);
    static QList<QPair<int, int>> findPathEdges(const QList<QPair<int, int>> &edges,
                                                int from, int to);
    void saveEdges(const QList<QPair<int, int>> &edges);
};

#endif // GROUPPREFERENCEMANAGER_H
