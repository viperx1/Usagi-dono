#ifndef ANIMECHAIN_H
#define ANIMECHAIN_H

#include <QList>
#include <QString>
#include <QPair>
#include <QMap>
#include <QDateTime>
#include <functional>

// Forward declaration - use full namespace path in MyListCardManager
class MyListCardManager;

/**
 * AnimeChain - Manages anime series chains with relation data
 * 
 * This class encapsulates chain building logic and holds relation data
 * for efficient merging and expansion operations.
 * 
 * Design principles:
 * - Holds anime IDs AND their prequel/sequel relations
 * - Provides interface for checking relations and merging chains
 * - No internal gaps allowed - all relations must be resolved
 * - Can expand to include related anime not in original input
 */
class AnimeChain
{
public:
    // Sort criteria for chain comparison
    enum class SortCriteria {
        ByRepresentativeTitle,
        ByRepresentativeDate,
        ByRepresentativeType,
        ByChainLength,
        ByRepresentativeId,
        ByRepresentativeEpisodeCount,
        ByRepresentativeCompletion,
        ByRepresentativeLastPlayed,
        ByRecentEpisodeAirDate
    };
    
    // Forward declaration of CardCreationData from MyListCardManager
    template<typename T>
    using CardDataMap = QMap<int, T>;
    
    // Relation lookup function type: aid -> (prequel_aid, sequel_aid)
    using RelationLookupFunc = std::function<QPair<int,int>(int)>;
    
    AnimeChain() = default;
    
    // Construct from a single anime ID with relation lookup function
    explicit AnimeChain(int aid, RelationLookupFunc lookupFunc);
    
    // Construct from a list of anime IDs (for backward compatibility)
    explicit AnimeChain(const QList<int>& animeIds) : m_animeIds(animeIds) {}
    
    // Get the list of anime IDs in this chain (ordered from prequel to sequel)
    QList<int> getAnimeIds() const { return m_animeIds; }
    
    // Get the first (representative) anime ID for external sorting
    int getRepresentativeAnimeId() const {
        return m_animeIds.isEmpty() ? 0 : m_animeIds.first();
    }
    
    // Get the last anime ID in the chain
    int getLastAnimeId() const {
        return m_animeIds.isEmpty() ? 0 : m_animeIds.last();
    }
    
    // Get chain size
    int size() const { return m_animeIds.size(); }
    
    // Check if chain is empty
    bool isEmpty() const { return m_animeIds.isEmpty(); }
    
    // Check if chain contains a specific anime ID
    bool contains(int aid) const { return m_animeIds.contains(aid); }

    // Remove an anime from this chain (used when its terminal AniDB entry is deleted)
    bool removeAnime(int aid) {
        if (!m_animeIds.removeOne(aid)) {
            return false;
        }
        m_relations.remove(aid);
        return true;
    }
    
    // Get unbound relations for an anime (not already in this chain)
    // Returns (prequel_aid, sequel_aid) where 0 means no relation
    QPair<int,int> getUnboundRelations(int aid) const;
    
    // Check if this chain can merge with an anime (has connecting relation)
    bool canMergeWith(int aid) const;
    
    // Check if this chain can merge with another chain
    bool canMergeWith(const AnimeChain& other) const;
    
    // Merge another chain into this one
    // Returns true if successful, false if chains don't connect
    bool mergeWith(const AnimeChain& other, RelationLookupFunc lookupFunc);
    
    // Expand chain by following unbound relations
    // Continues until no more relations can be found
    void expand(RelationLookupFunc lookupFunc);
    
    // Order the anime IDs in the chain from prequel to sequel
    void orderChain();
    
    // Comparison operators for sorting (default: by representative ID)
    bool operator<(const AnimeChain& other) const;
    bool operator>(const AnimeChain& other) const;
    bool operator==(const AnimeChain& other) const;
    
    // Compare with another chain using specified criteria (template version for CardCreationData)
    // Returns: <0 if this < other, 0 if equal, >0 if this > other
    template<typename CardCreationData>
    int compareWith(const AnimeChain& other,
                    const QMap<int, CardCreationData>& dataCache,
                    SortCriteria criteria,
                    bool ascending) const;
    
    // Parse relation data and build a series chain
    // Returns a list of anime IDs in order from prequel to sequel
    static QList<int> buildChainFromRelations(
        int startAid,
        const QMap<int, QPair<QString, QString>>& relationData);
    
private:
    QList<int> m_animeIds;  // Ordered list of anime IDs (prequel to sequel)
    QMap<int, QPair<int,int>> m_relations;  // aid -> (prequel_aid, sequel_aid)
};

// Template implementation must be in header
template<typename CardCreationData>
int AnimeChain::compareWith(
    const AnimeChain& other,
    const QMap<int, CardCreationData>& dataCache,
    SortCriteria criteria,
    bool ascending) const
{
    // Helper lambda to check if all anime in a list are hidden
    // Returns false if any anime is missing from cache (treated as visible)
    auto isChainFullyHidden = [&dataCache](const QList<int>& animeIds) -> bool {
        for (int aid : animeIds) {
            if (dataCache.contains(aid)) {
                if (!dataCache[aid].isHidden) {
                    return false;  // Found a non-hidden anime
                }
            } else {
                // Missing data treated as visible (safe default for visibility)
                return false;
            }
        }
        return true;  // All anime in chain are hidden
    };
    
    // Check if entire chains are hidden (all anime in chain are hidden)
    // If a chain has at least one non-hidden anime, it's not considered a "hidden chain"
    bool myChainAllHidden = isChainFullyHidden(m_animeIds);
    bool otherChainAllHidden = isChainFullyHidden(other.m_animeIds);
    
    // If only one chain is entirely hidden, hidden chain goes to the end
    if (myChainAllHidden != otherChainAllHidden) {
        // Hidden chains always sort to the end regardless of sort order direction
        // Return negative if this chain should come first, positive if other should come first
        return otherChainAllHidden ? -1 : 1;
    }
    
    int result = 0;
    int myAid = getRepresentativeAnimeId();
    int otherAid = other.getRepresentativeAnimeId();
    
    if (!dataCache.contains(myAid) || !dataCache.contains(otherAid)) {
        // Fallback to ID comparison if data not available
        result = myAid - otherAid;
    } else {
        const CardCreationData& myData = dataCache[myAid];
        const CardCreationData& otherData = dataCache[otherAid];
        
        switch (criteria) {
            case SortCriteria::ByRepresentativeTitle:
                result = myData.animeTitle.compare(otherData.animeTitle, Qt::CaseInsensitive);
                break;
            case SortCriteria::ByRepresentativeDate:
                result = myData.startDate.compare(otherData.startDate);
                break;
            case SortCriteria::ByRepresentativeType:
                result = myData.typeName.compare(otherData.typeName);
                break;
            case SortCriteria::ByChainLength:
                result = size() - other.size();
                break;
            case SortCriteria::ByRepresentativeEpisodeCount: {
                int myEpisodes = myData.stats.normalEpisodes() + myData.stats.otherEpisodes();
                int otherEpisodes = otherData.stats.normalEpisodes() + otherData.stats.otherEpisodes();
                result = myEpisodes - otherEpisodes;
                break;
            }
            case SortCriteria::ByRepresentativeCompletion: {
                int myTotal = myData.stats.normalEpisodes() + myData.stats.otherEpisodes();
                int myViewed = myData.stats.normalViewed() + myData.stats.otherViewed();
                double myCompletion = (myTotal > 0) ? static_cast<double>(myViewed) / myTotal : 0.0;
                
                int otherTotal = otherData.stats.normalEpisodes() + otherData.stats.otherEpisodes();
                int otherViewed = otherData.stats.normalViewed() + otherData.stats.otherViewed();
                double otherCompletion = (otherTotal > 0) ? static_cast<double>(otherViewed) / otherTotal : 0.0;
                
                // Use epsilon for floating-point comparison
                const double epsilon = 1e-9;
                double diff = myCompletion - otherCompletion;
                if (diff < -epsilon) result = -1;
                else if (diff > epsilon) result = 1;
                else result = 0;
                break;
            }
            case SortCriteria::ByRepresentativeLastPlayed: {
                qint64 myLastPlayed = myData.lastPlayed;
                qint64 otherLastPlayed = otherData.lastPlayed;
                
                // Never played items (0) must always appear at the end in sorted order,
                // regardless of ascending/descending. To achieve this when the result
                // is conditionally negated based on 'ascending' at the end of this function,
                // we pre-adjust the result value here.
                if (myLastPlayed == 0 && otherLastPlayed == 0) {
                    result = 0;
                } else if (myLastPlayed == 0) {
                    // This anime is unplayed: should appear after the other (which is played).
                    // Pre-adjust so that after potential negation, unplayed is still > played.
                    result = ascending ? 1 : -1;
                } else if (otherLastPlayed == 0) {
                    // Other anime is unplayed: should appear after this (which is played).
                    // Pre-adjust so that after potential negation, this is still < unplayed.
                    result = ascending ? -1 : 1;
                } else {
                    // Normal comparison: both have been played
                    if (myLastPlayed < otherLastPlayed) result = -1;
                    else if (myLastPlayed > otherLastPlayed) result = 1;
                    else result = 0;
                }
                break;
            }
            case SortCriteria::ByRecentEpisodeAirDate: {
                // For chains with mixed hidden/non-hidden anime, use the most recent air date
                // from non-hidden anime only. This prevents chains with some hidden anime
                // from appearing at the top when they should be at the bottom.
                auto getChainAirDate = [&dataCache](const QList<int>& animeIds, bool chainFullyHidden) -> qint64 {
                    if (chainFullyHidden || animeIds.isEmpty()) {
                        // For fully hidden chains or empty chains, use representative (first) anime
                        if (animeIds.isEmpty() || !dataCache.contains(animeIds.first())) {
                            return 0;
                        }
                        return dataCache[animeIds.first()].recentEpisodeAirDate;
                    }
                    
                    // For chains with at least one non-hidden anime, find the most recent
                    // air date among non-hidden anime only
                    qint64 maxAirDate = 0;
                    for (int aid : animeIds) {
                        if (dataCache.contains(aid) && !dataCache[aid].isHidden) {
                            if (dataCache[aid].recentEpisodeAirDate > maxAirDate) {
                                maxAirDate = dataCache[aid].recentEpisodeAirDate;
                            }
                        }
                    }
                    return maxAirDate;
                };
                
                qint64 myRecentAirDate = getChainAirDate(m_animeIds, myChainAllHidden);
                qint64 otherRecentAirDate = getChainAirDate(other.m_animeIds, otherChainAllHidden);
                
                // Get current timestamp to check for not-yet-aired anime
                // Note: Called once per comparison during std::sort. While this could be optimized
                // by passing as a parameter, the impact is minimal because:
                // 1. QDateTime::currentSecsSinceEpoch() is fast (uses cached system time)
                // 2. Sort operations complete in milliseconds even for large lists
                // 3. Timestamp doesn't change meaningfully during a single sort
                // Alternative would require modifying compareWith signature which is used by std::sort
                qint64 currentTimestamp = QDateTime::currentSecsSinceEpoch();
                
                // Check if anime haven't aired yet (air date is in the future)
                bool myNotYetAired = (myRecentAirDate > 0 && myRecentAirDate > currentTimestamp);
                bool otherNotYetAired = (otherRecentAirDate > 0 && otherRecentAirDate > currentTimestamp);
                
                // Handle special cases first: no air date always goes to the very end
                // Pre-adjust result for 'ascending' flag since result will be negated at line 303 for descending
                if (myRecentAirDate == 0 && otherRecentAirDate == 0) {
                    // Both have no air date
                    result = 0;
                } else if (myRecentAirDate == 0) {
                    // No air date: should appear after everything (aired AND not-yet-aired)
                    // When ascending=true: return result as-is, so 1 means this > other
                    // When ascending=false: return -result, so -1 becomes 1, meaning this > other
                    result = ascending ? 1 : -1;
                } else if (otherRecentAirDate == 0) {
                    // Other has no air date: should appear after this (whether this is aired or not-yet-aired)
                    result = ascending ? -1 : 1;
                } else if (myNotYetAired != otherNotYetAired) {
                    // One is not-yet-aired (with date), other has aired (both have non-zero dates)
                    // Aired anime comes first
                    // When ascending=true: return result as-is, so -1 means aired < not-yet-aired (correct)
                    // When ascending=false: return -result, so 1 becomes -1, meaning aired < not-yet-aired (correct)
                    result = otherNotYetAired ? (ascending ? -1 : 1) : (ascending ? 1 : -1);
                } else if (myNotYetAired && otherNotYetAired) {
                    // Both are not-yet-aired: compare normally but they both stay at the end
                    if (myRecentAirDate < otherRecentAirDate) result = -1;
                    else if (myRecentAirDate > otherRecentAirDate) result = 1;
                    else result = 0;
                } else {
                    // Normal comparison: both have air dates and both have aired
                    if (myRecentAirDate < otherRecentAirDate) result = -1;
                    else if (myRecentAirDate > otherRecentAirDate) result = 1;
                    else result = 0;
                }
                break;
            }
            case SortCriteria::ByRepresentativeId:
            default:
                result = myAid - otherAid;
                break;
        }
    }
    
    return ascending ? result : -result;
}

#endif // ANIMECHAIN_H
