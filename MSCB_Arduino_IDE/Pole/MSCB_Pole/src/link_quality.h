#pragma once

/**
 * @file link_quality.h
 * @brief Link-quality scoring, neighbor tracking, anti-flap hysteresis,
 *        backup parent selection, and route failure recovery.
 */

#include <stddef.h>
#include <stdint.h>

#include "mesh_protocol.h"

namespace mscb {
namespace mesh {

constexpr size_t   kMaxNeighbors            = 12;
constexpr uint8_t  kMinViableLinkScore      = 20;
constexpr uint8_t  kHopPenaltyPerHop        = 10;
constexpr uint8_t  kParentSwitchHysteresis  = 15;
constexpr uint8_t  kMinConfirmBeacons       = 2;
constexpr uint8_t  kMaxConsecutiveFailures  = 3;

struct NeighborEntry {
    bool     active               = false;
    uint64_t nodeId               = 0;
    uint64_t upstreamParentId     = 0; // Candidate's own parent (used to prevent loops)
    uint8_t  senderHopCount       = 0xFF;
    uint8_t  senderPathScore      = 0;
    int16_t  rssi                 = -127;
    int8_t   snrX4                = 0;
    uint8_t  emaReliabilityPct    = 80;
    uint8_t  linkScore            = 0;
    uint8_t  pathScore            = 0;
    uint8_t  goodBeaconCount      = 0;
    uint8_t  consecutiveFailures  = 0;
    uint32_t lastHeardMs          = 0;
};

struct ParentSelectionResult {
    bool     hasParent       = false;
    uint64_t primaryParentId = 0;
    uint64_t backupParentId  = 0;
    uint8_t  hopCount        = 0xFF;
    int16_t  primaryRssi     = -127;
    int8_t   primarySnrX4    = 0;
    uint8_t  primaryLinkScore = 0;
    uint8_t  primaryPathScore = 0;
    bool     changed         = false;
    const char* reason       = "NO_CHANGE";
};

uint8_t computeLinkScore(int16_t rssiDbm, float snrDb, uint8_t reliabilityPct);
uint8_t computePathScore(uint8_t linkScore, uint8_t senderPathScore, uint8_t senderHopCount);

class NeighborTable {
public:
    void clear();

    bool observeBeacon(uint64_t selfId,
                       uint64_t senderId,
                       uint64_t senderParentId,
                       uint8_t  senderHopCount,
                       uint8_t  senderPathScore,
                       int16_t  rssi,
                       float    snrDb,
                       uint32_t nowMs);

    void reportTxSuccess(uint64_t neighborId, uint32_t nowMs);
    void reportTxFailure(uint64_t neighborId);
    bool removeNeighbor(uint64_t neighborId);

    ParentSelectionResult selectParents(uint64_t currentParentId,
                                        uint32_t nowMs,
                                        uint32_t timeoutMs) const;

    const NeighborEntry* find(uint64_t nodeId) const;
    size_t copySortedCandidates(CandidateSummaryWire* out,
                                size_t maxOut,
                                uint32_t nowMs,
                                uint32_t timeoutMs) const;

private:
    NeighborEntry entries_[kMaxNeighbors]{};
};

} // namespace mesh
} // namespace mscb
