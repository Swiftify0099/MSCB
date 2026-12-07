#pragma once

/**
 * @file mesh_protocol.h
 * @brief Phase 2 LoRa multi-hop mesh wire framing, CRC16 validation,
 *        source-routed downstream envelopes, and duplicate suppression.
 */

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace mscb {
namespace mesh {

constexpr uint16_t kPacketMagic        = 0x4D53; // "MS"
constexpr uint8_t  kProtocolVersion    = 2;
constexpr uint64_t kBroadcastNodeId    = 0ULL;
constexpr uint64_t kGatewayNodeId      = 1ULL;

constexpr uint8_t  kMaxMeshHops        = 8;
constexpr size_t   kMaxMeshPayload     = 176;
constexpr size_t   kPacketHeaderBytes  = 43;
constexpr size_t   kPacketCrcBytes     = 2;
constexpr size_t   kMaxPacketBytes     = kPacketHeaderBytes + kMaxMeshPayload + kPacketCrcBytes;
constexpr size_t   kMaxCandidatesInRpt = 3;

enum class MeshMsgType : uint8_t {
    GATEWAY_BEACON   = 0x01,
    POLE_BEACON      = 0x02,
    DISCOVERY_REPORT = 0x03,
    ROUTE_ASSIGN     = 0x04,
    MESH_PING        = 0x05,
    MESH_PONG        = 0x06,
    RELAY_CMD        = 0x07,
    RELAY_ACK        = 0x08,
    HEARTBEAT        = 0x09,
    CHILD_STATUS     = 0x0A,
    TIME_SYNC_REQ    = 0x0B,
    TIME_SYNC_RESP   = 0x0C,
    SCHEDULE_SET     = 0x0D,
    SCHEDULE_ACK     = 0x0E,
    OTA_META         = 0x0F,
    OTA_CHUNK        = 0x10,
    OTA_STATUS       = 0x11,
    OTA_VERIFY_ACK   = 0x12,
    ROUTE_ASSIGN_ACK = 0x13
};

enum class RegStateWire : uint8_t {
    UNREGISTERED_OR_PENDING = 0,
    ACTIVE                  = 1,
    DELETED                 = 2
};

struct MeshPacket {
    uint16_t magic      = kPacketMagic;
    uint8_t  version    = kProtocolVersion;
    MeshMsgType msgType = MeshMsgType::GATEWAY_BEACON;

    uint64_t originId    = 0;
    uint64_t finalDestId = 0;
    uint64_t prevHopId   = 0;
    uint64_t nextHopId   = 0;

    uint32_t packetId    = 0;
    uint8_t  hopCount    = 0;
    uint8_t  maxHops     = kMaxMeshHops;
    uint8_t  payloadLen  = 0;
    uint8_t  payload[kMaxMeshPayload]{};
};

struct GatewayBeaconPayload {
    uint32_t gatewaySeq = 0;
};

struct PoleBeaconPayload {
    uint64_t parentId  = 0;
    uint8_t  hopCount  = 0xFF; // 0xFF = detached
    uint8_t  pathScore = 0;
    uint8_t  regState  = 0;
};

struct CandidateSummaryWire {
    uint64_t nodeId    = 0;
    uint8_t  hopCount  = 0xFF;
    uint8_t  linkScore = 0;
    int16_t  rssi      = -127;
    int8_t   snrX4     = 0;
};

struct DiscoveryReportPayload {
    uint64_t poleId           = 0;
    uint64_t selectedParentId = 0;
    uint64_t backupParentId   = 0;
    uint8_t  hopCount         = 0xFF;
    int16_t  parentRssi       = -127;
    int8_t   parentSnrX4      = 0;
    uint8_t  parentLinkScore  = 0;
    uint8_t  pathScore        = 0;
    int16_t  directGwRssi     = -32768;
    int8_t   directGwSnrX4    = 0;
    uint8_t  directGwScore    = 0;
    uint8_t  candidateCount   = 0;
    CandidateSummaryWire candidates[kMaxCandidatesInRpt]{};
};

struct RouteAssignPayload {
    uint8_t  regState         = 0;
    uint64_t assignedParentId = 0;
    uint32_t epoch            = 0;
};

struct RouteAssignAckPayload {
    uint64_t poleId          = 0;
    uint64_t appliedParentId = 0;
    uint32_t routeEpoch      = 0;
    uint8_t  appliedRegState = 0;
    uint8_t  hopCount        = 0xFF;
    uint8_t  routeApplyOk    = 0; // 1 = accepted/applied, 0 = rejected/invalid
};

struct MeshPingPayload {
    uint32_t nonce       = 0;
    uint32_t timestampMs = 0;
};

struct MeshPongPayload {
    uint32_t nonce         = 0;
    uint32_t echoTimeMs    = 0;
    uint64_t parentId      = 0;
    uint8_t  hopCount      = 0xFF;
    int16_t  rssi          = -127;
    int8_t   snrX4         = 0;
    uint8_t  linkScore     = 0;
};

enum class VoltageSensorStatus : uint8_t {
    VALID        = 0,
    UNCALIBRATED = 1,
    DISCONNECTED = 2,
    INVALID_PIN  = 3
};

enum class ChildEventCode : uint8_t {
    HEARTBEAT_LOST = 1,
    RECOVERED      = 2
};

constexpr uint8_t kHeartbeatLegacyLen     = 34;
constexpr uint8_t kHeartbeatExtV1Version  = 1;
constexpr uint8_t kHeartbeatExtV1Len      = 49;

struct HeartbeatPayload {
    uint64_t poleId               = 0;
    uint64_t parentId             = 0;
    uint8_t  hopCount             = 0xFF;
    int16_t  parentRssi           = -127;
    int8_t   parentSnrX4          = 0;
    uint8_t  linkScore            = 0;
    uint8_t  relayState           = 2; // 0=OFF, 1=ON, 2=UNKNOWN
    // Legacy R Phase compatibility representation (wire bytes 22..28)
    uint8_t  voltageStatus        = static_cast<uint8_t>(VoltageSensorStatus::UNCALIBRATED);
    uint16_t voltageDeciV         = 0; // Tenths of a Volt (valid ONLY when voltageStatus == VALID)
    uint32_t lastValidVoltAgeSec  = 0xFFFFFFFFUL;
    uint32_t lastExecutedSeq      = 0;
    uint8_t  timeValid            = 0;
    uint8_t  schedEnabled         = 0;

    // Version-1 Three-Phase Extension (wire bytes 34..48; backward-compatible with 34B receivers)
    bool     hasThreePhaseExt     = false;
    bool     extMalformed         = false;
    uint8_t  extVersion           = 0;
    uint8_t  yVoltageStatus       = static_cast<uint8_t>(VoltageSensorStatus::UNCALIBRATED);
    uint16_t yVoltageDeciV        = 0;
    uint32_t yLastValidVoltAgeSec = 0xFFFFFFFFUL;
    uint8_t  bVoltageStatus       = static_cast<uint8_t>(VoltageSensorStatus::UNCALIBRATED);
    uint16_t bVoltageDeciV        = 0;
    uint32_t bLastValidVoltAgeSec = 0xFFFFFFFFUL;
};

struct ChildStatusPayload {
    uint64_t childPoleId      = 0;
    uint64_t parentPoleId     = 0;
    uint8_t  eventCode        = 0; // ChildEventCode
    uint32_t msSinceLastHeard = 0;
};

struct TimeSyncReqPayload {
    uint64_t poleId      = 0;
    uint32_t reqNonce    = 0;
};

struct TimeSyncRespPayload {
    uint32_t reqNonce     = 0;
    uint32_t unixEpochSec = 0;
    int32_t  tzOffsetSec  = 0;
    uint8_t  timeValid    = 0; // 1 only if Gateway actually holds valid NTP time
};

struct RouteEnvelope {
    uint8_t  routeLen    = 0;
    uint8_t  routeCursor = 0;
    uint64_t hops[kMaxMeshHops]{};
    uint8_t  innerLen    = 0;
    uint8_t  innerPayload[kMaxMeshPayload]{};
};

// Utility functions
uint16_t computeCrc16Ccitt(const uint8_t* data, size_t len);
uint64_t normalizePoleIdFromMac(uint64_t efuseMac);
std::string formatNodeId(uint64_t nodeId);
bool parseNodeId(const std::string& hexStr, uint64_t& outId);

inline uint32_t seedPacketIdForBootEpoch(uint32_t bootEpoch) {
    // Partition outer LoRa packet IDs per boot epoch so live PacketDeduplicator
    // caches (48 entries) do not drop post-reboot packets as duplicates.
    return ((bootEpoch & 0xFFFFUL) << 16) + 1UL;
}

enum class PacketDecodeStatus : uint8_t {
    OK = 0,
    NULL_OR_ZERO_LEN,
    TOO_SHORT,
    TOO_LONG,
    INVALID_MAGIC,
    WRONG_PROTOCOL_VERSION,
    WRONG_PAYLOAD_LEN,
    CRC16_FAIL
};

struct PacketDecodeDetail {
    PacketDecodeStatus status             = PacketDecodeStatus::NULL_OR_ZERO_LEN;
    uint16_t           observedMagic      = 0;
    uint8_t            observedVersion    = 0;
    uint8_t            observedMsgType    = 0;
    uint8_t            declaredPayloadLen = 0;
    size_t             observedFrameLen   = 0;
    uint16_t           expectedCrc        = 0;
    uint16_t           actualCrc          = 0;
};

struct ProtocolCompatInfo {
    uint16_t magic                    = kPacketMagic;
    uint8_t  protocolVersion          = kProtocolVersion;
    uint8_t  maxMsgTypeId             = static_cast<uint8_t>(MeshMsgType::ROUTE_ASSIGN_ACK);
    uint8_t  headerBytes              = static_cast<uint8_t>(kPacketHeaderBytes);
    uint8_t  crcBytes                 = static_cast<uint8_t>(kPacketCrcBytes);
    uint8_t  gatewayBeaconPayloadBytes = 4;
    uint8_t  gatewayBeaconWireBytes   = 49;
    uint8_t  heartbeatLegacyBytes     = kHeartbeatLegacyLen;
    uint8_t  heartbeatExtV1Bytes      = kHeartbeatExtV1Len;
    uint8_t  routeEnvelopeHeaderBytes = 3;
    uint8_t  aesKeyBytes              = 16;
    uint8_t  gcmIvBytes               = 12;
    uint8_t  gcmTagBytes              = 16;
    uint8_t  aadBytes                 = 17;
};

const char* packetDecodeStatusToString(PacketDecodeStatus status);
ProtocolCompatInfo getProtocolCompatInfo();
std::string formatProtocolCompatSummary();

// Packet encode/decode (little-endian, bounds & CRC16 checked)
bool encodePacket(const MeshPacket& pkt, uint8_t* outBuf, size_t maxOutLen, size_t& outLen);
bool decodePacket(const uint8_t* buf, size_t len, MeshPacket& outPkt);
bool decodePacketDetailed(const uint8_t* buf,
                          size_t len,
                          MeshPacket& outPkt,
                          PacketDecodeDetail* outDetail = nullptr);

// Payload codecs
bool encodeGatewayBeacon(const GatewayBeaconPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodeGatewayBeacon(const uint8_t* in, size_t len, GatewayBeaconPayload& out);

bool encodePoleBeacon(const PoleBeaconPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodePoleBeacon(const uint8_t* in, size_t len, PoleBeaconPayload& out);

bool encodeDiscoveryReport(const DiscoveryReportPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodeDiscoveryReport(const uint8_t* in, size_t len, DiscoveryReportPayload& out);

bool encodeRouteAssign(const RouteAssignPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodeRouteAssign(const uint8_t* in, size_t len, RouteAssignPayload& out);

bool encodeRouteAssignAck(const RouteAssignAckPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodeRouteAssignAck(const uint8_t* in, size_t len, RouteAssignAckPayload& out);

bool encodeMeshPing(const MeshPingPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodeMeshPing(const uint8_t* in, size_t len, MeshPingPayload& out);

bool encodeMeshPong(const MeshPongPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodeMeshPong(const uint8_t* in, size_t len, MeshPongPayload& out);

bool encodeHeartbeat(const HeartbeatPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodeHeartbeat(const uint8_t* in, size_t len, HeartbeatPayload& out);

bool encodeChildStatus(const ChildStatusPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodeChildStatus(const uint8_t* in, size_t len, ChildStatusPayload& out);

bool encodeTimeSyncReq(const TimeSyncReqPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodeTimeSyncReq(const uint8_t* in, size_t len, TimeSyncReqPayload& out);

bool encodeTimeSyncResp(const TimeSyncRespPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen);
bool decodeTimeSyncResp(const uint8_t* in, size_t len, TimeSyncRespPayload& out);

// Downstream source-route envelope helpers
bool wrapRouteEnvelope(const std::vector<uint64_t>& routeHops,
                       const uint8_t* inner,
                       uint8_t innerLen,
                       uint8_t* out,
                       size_t maxOut,
                       uint8_t& outLen);
bool unwrapRouteEnvelope(const uint8_t* in, size_t len, RouteEnvelope& out);
bool advanceRouteEnvelope(RouteEnvelope& env, uint64_t& outNextHopId);

// Duplicate & loop suppression cache keyed by (originId, packetId)
class PacketDeduplicator {
public:
    static constexpr size_t kCacheSize = 48;

    bool seenAndRecord(uint64_t originId, uint32_t packetId);
    void clear();

private:
    struct Entry {
        uint64_t originId = 0;
        uint32_t packetId = 0;
        bool valid        = false;
    };

    Entry entries_[kCacheSize]{};
    size_t writeIdx_ = 0;
};

} // namespace mesh
} // namespace mscb
