#include <vmp_maximisers.h>

#include <vmp_clustertree.h>
#include <vmp_solverutils.h>

#include <algorithm>
#include <cassert>
#include <numeric>
#include <queue>
#include <ranges>
#include <unordered_set>

namespace vmp
{

/// Find the most efficient subset of guests to place on a host given a
/// mandatory subset size, accounting for the reward and page sharing within
/// the subset and with the host. Return nullopt if impossible.
static std::optional<std::vector<std::pair<const Guest *, int>>>
findMostEfficientSubset(const std::unordered_map<const Guest *, int> &unplaced, const Host &host,
                        int subsetSize)
{
    std::vector<std::pair<const Guest *, int>> guests(unplaced.begin(), unplaced.end());
    const int guestCount = static_cast<int>(guests.size());
    subsetSize = std::min(guestCount, subsetSize);

    std::optional<std::vector<std::pair<const Guest *, int>>> bestSubset;
    double bestSubsetValue = 0.0;

    std::vector<int> indices(subsetSize);
    std::iota(indices.begin(), indices.end(), 0);

    do {
        std::vector<std::pair<const Guest *, int>> subset;
        subset.reserve(subsetSize);
        for (const int index : indices) {
            subset.emplace_back(guests[index]);
        }

        std::vector<const Guest *> candidateView;
        candidateView.reserve(subsetSize);
        for (const auto &guest : subset | std::views::keys) {
            candidateView.push_back(guest);
        }

        if (!host.accommodatesGuests(candidateView.begin(), candidateView.end())) {
            continue;
        }

        const double rewardSum =
            std::accumulate(subset.begin(), subset.end(), 0.0,
                            [](double acc, const auto &guest) { return acc + guest.second; });

        const size_t pageCount =
            host.countPagesWithGuests(candidateView.begin(), candidateView.end());
        const double subsetValue = rewardSum / static_cast<double>(1 + pageCount);

        if (subsetValue > bestSubsetValue) {
            bestSubset = std::move(subset);
            bestSubsetValue = subsetValue;
        }
    } while (nextComb(indices, guestCount));

    return bestSubset;
}

Host maximiseOneHostBySubsetEfficiency(const Instance &instance,
                                       const std::unordered_map<const Guest *, int> &profits,
                                       int initialSubsetSize)
{
    Host host(instance.capacity());
    std::unordered_map<const Guest *, int> unplaced = profits;

    while (!unplaced.empty()) {
        auto bestGuestSet = findMostEfficientSubset(unplaced, host, initialSubsetSize);
        // Try to reduce the subset size until we find a subset that can be accommodated
        while (!bestGuestSet.has_value() && --initialSubsetSize > 0) {
            bestGuestSet = findMostEfficientSubset(unplaced, host, initialSubsetSize);
        }

        if (!bestGuestSet.has_value()) {
            break;
        }

        for (const auto &guest : bestGuestSet.value() | std::views::keys) {
            unplaced.erase(guest);
            host.addGuest(guest);
        }
    }

    return host;
}

/* Suppose s is a subset of the nodes of a cluster n, and p is a profit
 * target. cost[n, s, j, p] is the least page count by which we can achieve
 * >= p by packing s on the server and optionally using nodes from the
 * first j children clusters of n.*/
struct ProfitOption
{
    ClusterTree::ClusterId cid;  // scenario considers the subtree rooted here
    size_t selectionMask;        // the nodes selected from this cluster
    size_t childCount;  // the subtrees rooted at children [0...childCount-1] of this cluster can be
                        // used
    size_t profitTarget;

    bool operator==(const ProfitOption &) const = default;

    [[nodiscard]] size_t hash() const
    {
        size_t h = std::hash<size_t>{}(cid);
        auto mix = [&h](const size_t v) {
            h ^= std::hash<size_t>{}(v) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        };
        mix(selectionMask);
        mix(childCount);
        mix(profitTarget);
        return h;
    }
};

struct CostEntry
{
    size_t pageCount = std::numeric_limits<size_t>::max();

    size_t childSelectionMask = 0;
    size_t childProfitTarget = 0;
};

static std::pair<std::vector<ClusterTree::NodeId>, std::unordered_set<int>>
selectNodesByMask(const ClusterTree &tree, const std::vector<ClusterTree::NodeId> &pool,
                  const uint64_t mask)
{
    std::unordered_set<int> pages;
    std::vector<ClusterTree::NodeId> selection;

    for (uint64_t i = 0; i < pool.size(); ++i) {
        if (mask & 1ULL << i) {
            const auto &nodePages = tree.pagesOfNode(pool[i]);
            pages.insert(nodePages.begin(), nodePages.end());
            selection.push_back(pool[i]);
        }
    }

    return { selection, pages };
}

static size_t makeAccessibleChildrenMask(const std::vector<ClusterTree::NodeId> &children,
                                         const std::vector<ClusterTree::NodeId> &allowedParents,
                                         const ClusterTree &tree)
{
    size_t accessibleChildrenMask = 0;
    for (size_t i = 0; i < children.size(); ++i) {
        const auto &trueParents = tree.parentsOfNode(children[i]);

        for (const ClusterTree::NodeId parentCandidate : allowedParents) {
            if (std::ranges::find(trueParents, parentCandidate) != trueParents.end()) {
                accessibleChildrenMask |= 1ULL << i;
                break;
            }
        }
    }
    return accessibleChildrenMask;
}

static bool checkAllAccessible(const size_t childrenMask, const size_t accessibleMask)
{
    return (childrenMask & ~accessibleMask) == 0;
}

static ProfitOption findLowestCostAccessibleOption(const auto &costs,
                                                   const ClusterTree::ClusterId cid,
                                                   const size_t accessibleMask,
                                                   const size_t profitTarget,
                                                   const ClusterTree &tree)
{
    const auto &nodes = tree.nodesOfCluster(cid);
    assert(nodes.size() < 64);

    const size_t degree = tree.childrenOfCluster(cid).size();

    // The empty selection is always accessible
    ProfitOption lowestCostOption{ cid, 0, degree, profitTarget };
    size_t lowestPageCount = costs.at(lowestCostOption).pageCount;

    for (uint64_t selectionMask = 1; selectionMask < 1ULL << nodes.size(); ++selectionMask) {
        if (!checkAllAccessible(selectionMask, accessibleMask)) {
            continue;
        }

        // Assume we have already processed the child nodes by topological sort
        const ProfitOption option{ cid, selectionMask, degree, profitTarget };
        const size_t pageCount = costs.at(option).pageCount;

        if (pageCount < lowestPageCount) {
            lowestPageCount = pageCount;
            lowestCostOption = option;
        }
    }
    return lowestCostOption;
}

static std::optional<ProfitOption>
findMostProfitableScenarioAtRoot(const auto &costs, const ClusterTree &tree, const size_t capacity)
{
    using ClusterId = ClusterTree::ClusterId;

    const ClusterId rootCid = tree.rootCluster();
    const size_t rootDegree = tree.childrenOfCluster(rootCid).size();

    size_t bestProfit = 0;
    std::optional<ProfitOption> bestProfitOption;

    for (auto &[key, value] : costs) {
        if (key.cid == rootCid && key.childCount == rootDegree && key.profitTarget > bestProfit &&
            value.pageCount <= capacity) {
            bestProfit = key.profitTarget;
            bestProfitOption = key;
        }
    }

    return bestProfitOption;
}

Host maximiseOneHostByClusterTree(const ClusterTree &tree,
                                  const std::unordered_map<const Guest *, int> &profits)
{
    using NodeId = ClusterTree::NodeId;
    using ClusterId = ClusterTree::ClusterId;

    const size_t capacity = tree.capacity();

    std::unordered_map<ProfitOption, CostEntry,
                       decltype([](const ProfitOption &k) { return k.hash(); })>
        costs;

    // The profit upper bound at each subtree is the sum of the profits in its leaves
    std::unordered_map<ClusterId, size_t> profitUpperBounds;

    // Topological sort:
    // Track the number of unvisited children for each cluster
    // We add a cluster to the frontier only once it has 0 unvisited children
    // As we need the cost table to have been computer for all its child entries
    std::unordered_map<ClusterId, size_t> unvisitedClusterChildCount;
    std::queue<ClusterId> clustersToVisit;

    for (ClusterId cid = 0; cid < tree.clusterCount(); ++cid) {
        const size_t childCount = tree.childrenOfCluster(cid).size();

        if ((unvisitedClusterChildCount[cid] = childCount) == 0) {
            clustersToVisit.push(cid);
        }
    }

    while (!clustersToVisit.empty()) {
        const ClusterId cid = clustersToVisit.front();
        // We consider one cluster at a time, bottom-up
        clustersToVisit.pop();

        // Decrement the unvisited child count of each parent
        const ClusterId parentCid = tree.parentOfCluster(cid);
        if (--unvisitedClusterChildCount[parentCid] == 0) {
            clustersToVisit.push(parentCid);
        }

        const auto &curNodes = tree.nodesOfCluster(cid);
        const auto &curChildren = tree.childrenOfCluster(cid);

        if (tree.isLeafCluster(cid)) {
            const auto &guest = tree.guestOfNode(curNodes.front());
            profitUpperBounds[cid] = profits.at(guest);
        }
        else {
            for (const ClusterId childCid : curChildren) {
                profitUpperBounds[cid] += profitUpperBounds.at(childCid);
            }
        }

        assert(curNodes.size() < 64);
        // Begin by considering every one of 2^(node count) choices of nodes from this cluster
        for (uint64_t curMask = 0; curMask < 1ULL << curNodes.size(); ++curMask) {
            const auto [curSelection, curSelectionPages] =
                selectNodesByMask(tree, curNodes, curMask);

            size_t profitMade = 0;
            for (const NodeId nid : curSelection) {
                if (tree.isLeafNode(nid)) {
                    profitMade += profits.at(tree.guestOfNode(nid));
                }
            }

            for (size_t profitTarget = 0; profitTarget <= profitUpperBounds[cid]; ++profitTarget) {
                // Initialise:
                // cost[n,s,0,p] = if (sum profit in s) >= p then |union pages in s| else +inf
                ProfitOption curKey{ cid, curMask, 0, profitTarget };
                if (curSelectionPages.size() > capacity || profitMade < profitTarget) {
                    costs[curKey] = CostEntry();
                }
                else {
                    costs[curKey] = { .pageCount = curSelectionPages.size() };
                }

                // Allow taking from the first j children at a time
                for (size_t j = 1; j <= curChildren.size(); ++j) {
                    // We will compute cost[n, s, j, p]
                    curKey = { cid, curMask, j, profitTarget };
                    // Try to do better than with j - 1 children
                    costs[curKey] = {
                        .pageCount = costs.at({ cid, curMask, j - 1, profitTarget }).pageCount
                    };

                    // Only those nodes in the child cluster that have at least one parent in
                    // the current selection are accessible, as the mask must be over all the
                    // cluster's nodes

                    // TODO as a performance optimisation, consider computing the subset of viable
                    // children first, then generate *its* subsets instead

                    const ClusterId newChildCid = curChildren[j - 1];
                    const auto &newChildNodes = tree.nodesOfCluster(newChildCid);
                    const size_t accessibleChildrenMask =
                        makeAccessibleChildrenMask(newChildNodes, curSelection, tree);

                    // Try to make `profitComplement` profit from the newly considered child
                    // cluster
                    for (size_t profitComplement = 0;
                         profitComplement <=
                         std::min(profitTarget, profitUpperBounds.at(newChildCid));
                         ++profitComplement) {
                        const ProfitOption childOption = findLowestCostAccessibleOption(
                            costs, newChildCid, accessibleChildrenMask, profitComplement, tree);
                        const size_t childPageCount = costs.at(childOption).pageCount;
                        const size_t prevPageCount =
                            costs.at({ cid, curMask, j - 1, profitTarget - profitComplement })
                                .pageCount;

                        if (childPageCount == std::numeric_limits<size_t>::max() ||
                            prevPageCount == std::numeric_limits<size_t>::max()) {
                            continue;
                        }

                        const size_t candidatePageCount = prevPageCount + childPageCount;

                        if (candidatePageCount <= capacity &&
                            candidatePageCount < costs.at(curKey).pageCount) {
                            costs[curKey] = { candidatePageCount, childOption.selectionMask,
                                              profitComplement };
                        }
                    }
                }
            }
        }
    }

    Host host(capacity);

    const auto bestOption = findMostProfitableScenarioAtRoot(costs, tree, capacity);
    if (!bestOption.has_value()) {
        return host;
    }

    // Backtrack to reconstruct the guest vector
    std::vector<const Guest *> guests;
    std::vector<ProfitOption> optionsToVisit{ *bestOption };

    while (!optionsToVisit.empty()) {
        ProfitOption option = optionsToVisit.back();
        optionsToVisit.pop_back();

        const auto &nodes = tree.nodesOfCluster(option.cid);
        for (size_t i = 0; i < nodes.size(); ++i) {
            if (option.selectionMask & 1ULL << i && tree.isLeafNode(nodes[i])) {
                guests.push_back(tree.guestOfNode(nodes[i]));
            }
        }

        for (; option.childCount > 0; --option.childCount) {
            const CostEntry &cost = costs.at(option);
            const ClusterId childCid = tree.childrenOfCluster(option.cid)[option.childCount - 1];

            optionsToVisit.push_back({ childCid, cost.childSelectionMask,
                                       tree.childrenOfCluster(childCid).size(),
                                       cost.childProfitTarget });
            option.profitTarget -= cost.childProfitTarget;
        }
    }

    host.addGuests(guests.begin(), guests.end());
    return host;
}

}  // namespace vmp