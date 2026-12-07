#include "link_quality.h"

#include <algorithm>
#include <cmath>

namespace mscb {
namespace mesh {

namespace {

int clampInt(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

} // namespace

uint8_t computeLinkScore(int16_t rssiDbm, float snrDb, uint8_t reliabilityPct) {
    // Normalize RSSI: -120 dBm -> 0, -50 dBm -> 100
    const int rssiNorm = clampInt(((static_cast<int>(rssiDbm) + 120) * 100) / 70, 0, 100);

    // Normalize SNR: -15 dB -> 0, +10 dB -> 100
    const int snrScaled = static_cast<int>(std::lround((snrDb + 15.0f) * 4.0f));
    const int snrNorm = clampInt(snrScaled, 0, 100);

    const int relNorm = clampInt(static_cast<int>(reliabilityPct), 0, 100);

    // Weighted composite: 40% RSSI + 40% SNR + 20% packet reliability
    const int score = (rssiNorm * 40 + snrNorm * 40 + relNorm * 20) / 100;
    return static_cast<uint8_t>(clampInt(score, 0, 100));
}

uint8_t computePathScore(uint8_t linkScore, uint8_t senderPathScore, uint8_t senderHopCount) {
    if (senderHopCount == 0) {
        return linkScore; // Direct Gateway link
    }
    // End-to-end bottleneck awareness: blend local hop link with upstream path score minus hop penalty
    const int bottleneck = std::min(static_cast<int>(linkScore), static_cast<int>(senderPathScore));
    const int avgScore   = (static_cast<int>(linkScore) + bottleneck) / 2;
    const int penalty    = static_cast<int>(senderHopCount) * static_cast<int>(kHopPenaltyPerHop);
    return static_cast<uint8_t>(clampInt(avgScore - penalty, 0, 100));
}

void NeighborTable::clear() {
    for (size_t i = 0; i < kMaxNeighbors; ++i) {
        entries_[i] = NeighborEntry{};
    }
}

bool NeighborTable::observeBeacon(uint64_t selfId,
                                  uint64_t senderId,
                                  uint64_t senderParentId,
                                  uint8_t  senderHopCount,
                                  uint8_t  senderPathScore,
                                  int16_t  rssi,
                                  float    snrDb,
                                  uint32_t nowMs) {
    if (senderId == kBroadcastNodeId || senderId == selfId) {
        return false;
    }
    // Reject unattached senders, direct/known ancestor loops, or max-hop saturation
    if (senderHopCount == 0xFF || senderParentId == selfId || (senderHopCount + 1) >= kMaxMeshHops) {
        return false;
    }
    uint64_t cursor = senderParentId;
    for (size_t depth = 0; depth < kMaxNeighbors && cursor != 0 && cursor != kGatewayNodeId; ++depth) {
        if (cursor == selfId) {
            return false;
        }
        const NeighborEntry* anc = find(cursor);
        if (!anc) {
            break;
        }
        cursor = anc->upstreamParentId;
    }

    NeighborEntry* slot = nullptr;
    NeighborEntry* oldest = &entries_[0];
    for (size_t i = 0; i < kMaxNeighbors; ++i) {
        if (entries_[i].active && entries_[i].nodeId == senderId) {
            slot = &entries_[i];
            break;
        }
        if (!entries_[i].active && slot == nullptr) {
            slot = &entries_[i];
        }
        if (entries_[i].lastHeardMs < oldest->lastHeardMs) {
            oldest = &entries_[i];
        }
    }
    if (slot == nullptr) {
        slot = oldest;
    }

    const bool isNew = (!slot->active || slot->nodeId != senderId);
    if (isNew) {
        *slot = NeighborEntry{};
        slot->active = true;
        slot->nodeId = senderId;
        slot->emaReliabilityPct = 85;
        slot->goodBeaconCount = 1;
    } else {
        // Reward continuous beacon reception with EMA reliability nudge upward
        const int nextRel = (static_cast<int>(slot->emaReliabilityPct) * 3 + 100) / 4;
        slot->emaReliabilityPct = static_cast<uint8_t>(clampInt(nextRel, 0, 100));
        if (slot->goodBeaconCount < 250) {
            ++slot->goodBeaconCount;
        }
    }

    slot->upstreamParentId    = senderParentId;
    slot->senderHopCount      = senderHopCount;
    slot->senderPathScore     = (senderHopCount == 0) ? 100 : senderPathScore;
    slot->rssi                = rssi;
    slot->snrX4               = static_cast<int8_t>(clampInt(static_cast<int>(std::lround(snrDb * 4.0f)), -128, 127));
    slot->consecutiveFailures = 0;
    slot->lastHeardMs         = nowMs;
    slot->linkScore           = computeLinkScore(rssi, snrDb, slot->emaReliabilityPct);
    slot->pathScore           = computePathScore(slot->linkScore, slot->senderPathScore, senderHopCount);
    return true;
}

void NeighborTable::reportTxSuccess(uint64_t neighborId, uint32_t nowMs) {
    for (size_t i = 0; i < kMaxNeighbors; ++i) {
        if (entries_[i].active && entries_[i].nodeId == neighborId) {
            entries_[i].consecutiveFailures = 0;
            entries_[i].lastHeardMs = nowMs;
            const int nextRel = (static_cast<int>(entries_[i].emaReliabilityPct) * 3 + 100) / 4;
            entries_[i].emaReliabilityPct = static_cast<uint8_t>(clampInt(nextRel, 0, 100));
            const float snrDb = static_cast<float>(entries_[i].snrX4) / 4.0f;
            entries_[i].linkScore = computeLinkScore(entries_[i].rssi, snrDb, entries_[i].emaReliabilityPct);
            entries_[i].pathScore = computePathScore(entries_[i].linkScore, entries_[i].senderPathScore, entries_[i].senderHopCount);
            return;
        }
    }
}

void NeighborTable::reportTxFailure(uint64_t neighborId) {
    for (size_t i = 0; i < kMaxNeighbors; ++i) {
        if (entries_[i].active && entries_[i].nodeId == neighborId) {
            if (entries_[i].consecutiveFailures < 250) {
                ++entries_[i].consecutiveFailures;
            }
            const int nextRel = (static_cast<int>(entries_[i].emaReliabilityPct) * 2) / 3;
            entries_[i].emaReliabilityPct = static_cast<uint8_t>(clampInt(nextRel, 0, 100));
            const float snrDb = static_cast<float>(entries_[i].snrX4) / 4.0f;
            entries_[i].linkScore = computeLinkScore(entries_[i].rssi, snrDb, entries_[i].emaReliabilityPct);
            entries_[i].pathScore = computePathScore(entries_[i].linkScore, entries_[i].senderPathScore, entries_[i].senderHopCount);
            return;
        }
    }
}

bool NeighborTable::removeNeighbor(uint64_t neighborId) {
    for (size_t i = 0; i < kMaxNeighbors; ++i) {
        if (entries_[i].active && entries_[i].nodeId == neighborId) {
            entries_[i] = NeighborEntry{};
            return true;
        }
    }
    return false;
}

const NeighborEntry* NeighborTable::find(uint64_t nodeId) const {
    for (size_t i = 0; i < kMaxNeighbors; ++i) {
        if (entries_[i].active && entries_[i].nodeId == nodeId) {
            return &entries_[i];
        }
    }
    return nullptr;
}

ParentSelectionResult NeighborTable::selectParents(uint64_t currentParentId,
                                                   uint32_t nowMs,
                                                   uint32_t timeoutMs) const {
    ParentSelectionResult res;

    auto isAlive = [&](const NeighborEntry& e) -> bool {
        if (!e.active) return false;
        if (e.consecutiveFailures >= kMaxConsecutiveFailures) return false;
        if (e.linkScore < kMinViableLinkScore) return false;
        return (nowMs - e.lastHeardMs) <= timeoutMs;
    };

    const NeighborEntry* current = (currentParentId != 0) ? find(currentParentId) : nullptr;
    const bool currentHealthy = (current != nullptr) && isAlive(*current);

    // Find best and second-best live candidates
    const NeighborEntry* best = nullptr;
    const NeighborEntry* second = nullptr;
    for (size_t i = 0; i < kMaxNeighbors; ++i) {
        const auto& e = entries_[i];
        if (!isAlive(e)) {
            continue;
        }
        if (best == nullptr ||
            e.pathScore > best->pathScore ||
            (e.pathScore == best->pathScore && e.senderHopCount < best->senderHopCount)) {
            second = best;
            best = &e;
        } else if (second == nullptr ||
                   e.pathScore > second->pathScore ||
                   (e.pathScore == second->pathScore && e.senderHopCount < second->senderHopCount)) {
            second = &e;
        }
    }

    if (best == nullptr) {
        res.hasParent = false;
        res.changed = (currentParentId != 0);
        res.reason = (currentParentId != 0) ? "NO_LIVE_PARENT" : "NO_NEIGHBORS";
        return res;
    }

    const NeighborEntry* chosen = best;
    const char* reason = "INITIAL_SELECT";

    if (currentHealthy) {
        // Hysteresis: keep current healthy parent unless best is materially better & stable
        const bool materiallyBetter =
            (best->nodeId != current->nodeId) &&
            (best->pathScore >= static_cast<uint8_t>(std::min(100, static_cast<int>(current->pathScore) + kParentSwitchHysteresis))) &&
            (best->goodBeaconCount >= kMinConfirmBeacons);

        if (materiallyBetter) {
            chosen = best;
            reason = "HYSTERESIS_BETTER_PARENT";
        } else {
            chosen = current;
            reason = "KEEP_STABLE_PARENT";
        }
    } else if (currentParentId != 0) {
        reason = "ROUTE_RECOVERY_FAILOVER";
    }

    // Pick backup parent distinct from chosen
    const NeighborEntry* backup = nullptr;
    if (best->nodeId != chosen->nodeId) {
        backup = best;
    } else if (second != nullptr && second->nodeId != chosen->nodeId) {
        backup = second;
    }

    res.hasParent        = true;
    res.primaryParentId  = chosen->nodeId;
    res.backupParentId   = (backup != nullptr) ? backup->nodeId : 0;
    res.hopCount         = static_cast<uint8_t>(chosen->senderHopCount + 1);
    res.primaryRssi      = chosen->rssi;
    res.primarySnrX4     = chosen->snrX4;
    res.primaryLinkScore = chosen->linkScore;
    res.primaryPathScore = chosen->pathScore;
    res.changed          = (chosen->nodeId != currentParentId);
    res.reason           = reason;
    return res;
}

size_t NeighborTable::copySortedCandidates(CandidateSummaryWire* out,
                                           size_t maxOut,
                                           uint32_t nowMs,
                                           uint32_t timeoutMs) const {
    if (!out || maxOut == 0) {
        return 0;
    }
    const NeighborEntry* list[kMaxNeighbors];
    size_t count = 0;
    for (size_t i = 0; i < kMaxNeighbors; ++i) {
        if (entries_[i].active && (nowMs - entries_[i].lastHeardMs) <= timeoutMs) {
            list[count++] = &entries_[i];
        }
    }
    std::sort(list, list + count, [](const NeighborEntry* a, const NeighborEntry* b) {
        if (a->pathScore != b->pathScore) return a->pathScore > b->pathScore;
        return a->linkScore > b->linkScore;
    });
    const size_t n = std::min(count, maxOut);
    for (size_t i = 0; i < n; ++i) {
        out[i].nodeId    = list[i]->nodeId;
        out[i].hopCount  = list[i]->senderHopCount;
        out[i].linkScore = list[i]->linkScore;
        out[i].rssi      = list[i]->rssi;
        out[i].snrX4     = list[i]->snrX4;
    }
    return n;
}

} // namespace mesh
} // namespace mscb
