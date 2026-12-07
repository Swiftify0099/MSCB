#include "mesh_protocol.h"

#include <cctype>
#include <cstdio>
#include <cstring>

namespace mscb {
namespace mesh {

namespace {

void writeU16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

void writeU32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

void writeU64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
    }
}

uint16_t readU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t readU64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= (static_cast<uint64_t>(p[i]) << (8 * i));
    }
    return v;
}

} // namespace

uint16_t computeCrc16Ccitt(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int b = 0; b < 8; ++b) {
            if (crc & 0x8000) {
                crc = static_cast<uint16_t>((crc << 1) ^ 0x1021);
            } else {
                crc = static_cast<uint16_t>(crc << 1);
            }
        }
    }
    return crc;
}

uint64_t normalizePoleIdFromMac(uint64_t efuseMac) {
    // Preserve 48-bit factory eFuse MAC and ensure non-reserved ID (> 1)
    uint64_t id = efuseMac & 0x0000FFFFFFFFFFFFULL;
    if (id <= kGatewayNodeId) {
        id |= 0x0000000000000002ULL;
    }
    return id;
}

std::string formatNodeId(uint64_t nodeId) {
    if (nodeId == kGatewayNodeId) {
        return "GATEWAY";
    }
    if (nodeId == kBroadcastNodeId) {
        return "BROADCAST";
    }
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%012llX", static_cast<unsigned long long>(nodeId & 0x0000FFFFFFFFFFFFULL));
    return std::string(buf);
}

bool parseNodeId(const std::string& hexStr, uint64_t& outId) {
    if (hexStr == "GATEWAY" || hexStr == "GW") {
        outId = kGatewayNodeId;
        return true;
    }
    if (hexStr.empty() || hexStr.size() > 16) {
        return false;
    }
    uint64_t val = 0;
    for (unsigned char ch : hexStr) {
        if (!std::isxdigit(ch)) {
            return false;
        }
        val <<= 4;
        if (ch >= '0' && ch <= '9') {
            val |= static_cast<uint64_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            val |= static_cast<uint64_t>(ch - 'a' + 10);
        } else {
            val |= static_cast<uint64_t>(ch - 'A' + 10);
        }
    }
    if (val == kBroadcastNodeId) {
        return false;
    }
    outId = val;
    return true;
}

bool encodePacket(const MeshPacket& pkt, uint8_t* outBuf, size_t maxOutLen, size_t& outLen) {
    if (!outBuf || pkt.payloadLen > kMaxMeshPayload) {
        return false;
    }
    const size_t needed = kPacketHeaderBytes + pkt.payloadLen + kPacketCrcBytes;
    if (maxOutLen < needed) {
        return false;
    }

    writeU16(outBuf + 0, pkt.magic);
    outBuf[2] = pkt.version;
    outBuf[3] = static_cast<uint8_t>(pkt.msgType);
    writeU64(outBuf + 4, pkt.originId);
    writeU64(outBuf + 12, pkt.finalDestId);
    writeU64(outBuf + 20, pkt.prevHopId);
    writeU64(outBuf + 28, pkt.nextHopId);
    writeU32(outBuf + 36, pkt.packetId);
    outBuf[40] = pkt.hopCount;
    outBuf[41] = pkt.maxHops;
    outBuf[42] = pkt.payloadLen;

    if (pkt.payloadLen > 0) {
        std::memcpy(outBuf + kPacketHeaderBytes, pkt.payload, pkt.payloadLen);
    }

    const uint16_t crc = computeCrc16Ccitt(outBuf, kPacketHeaderBytes + pkt.payloadLen);
    writeU16(outBuf + kPacketHeaderBytes + pkt.payloadLen, crc);
    outLen = needed;
    return true;
}

const char* packetDecodeStatusToString(PacketDecodeStatus status) {
    switch (status) {
        case PacketDecodeStatus::OK:                     return "OK";
        case PacketDecodeStatus::NULL_OR_ZERO_LEN:       return "NULL_OR_ZERO_LEN";
        case PacketDecodeStatus::TOO_SHORT:              return "TOO_SHORT";
        case PacketDecodeStatus::TOO_LONG:               return "TOO_LONG";
        case PacketDecodeStatus::INVALID_MAGIC:          return "INVALID_MAGIC";
        case PacketDecodeStatus::WRONG_PROTOCOL_VERSION: return "WRONG_PROTOCOL_VERSION";
        case PacketDecodeStatus::WRONG_PAYLOAD_LEN:      return "WRONG_PAYLOAD_LEN";
        case PacketDecodeStatus::CRC16_FAIL:             return "CRC16_FAIL";
        default:                                         return "UNKNOWN";
    }
}

ProtocolCompatInfo getProtocolCompatInfo() {
    return ProtocolCompatInfo{};
}

std::string formatProtocolCompatSummary() {
    const ProtocolCompatInfo info = getProtocolCompatInfo();
    char buf[192];
    std::snprintf(buf,
                  sizeof(buf),
                  "magic=0x%04X,proto_ver=%u,hdr=%u,crc=%u,gw_beacon=%uB(%u+%u+%u),max_msg=0x%02X,hb=%u/%uB,env_hdr=%uB,aes=%uB/%uB/%uB",
                  static_cast<unsigned>(info.magic),
                  static_cast<unsigned>(info.protocolVersion),
                  static_cast<unsigned>(info.headerBytes),
                  static_cast<unsigned>(info.crcBytes),
                  static_cast<unsigned>(info.gatewayBeaconWireBytes),
                  static_cast<unsigned>(info.headerBytes),
                  static_cast<unsigned>(info.gatewayBeaconPayloadBytes),
                  static_cast<unsigned>(info.crcBytes),
                  static_cast<unsigned>(info.maxMsgTypeId),
                  static_cast<unsigned>(info.heartbeatLegacyBytes),
                  static_cast<unsigned>(info.heartbeatExtV1Bytes),
                  static_cast<unsigned>(info.routeEnvelopeHeaderBytes),
                  static_cast<unsigned>(info.aesKeyBytes),
                  static_cast<unsigned>(info.gcmIvBytes),
                  static_cast<unsigned>(info.gcmTagBytes));
    return std::string(buf);
}

bool decodePacketDetailed(const uint8_t* buf,
                          size_t len,
                          MeshPacket& outPkt,
                          PacketDecodeDetail* outDetail) {
    PacketDecodeDetail local{};
    local.observedFrameLen = len;

    auto finish = [&](PacketDecodeStatus st, bool ok) -> bool {
        local.status = st;
        if (outDetail) {
            *outDetail = local;
        }
        return ok;
    };

    if (!buf || len == 0) {
        return finish(PacketDecodeStatus::NULL_OR_ZERO_LEN, false);
    }
    if (len >= 2) {
        local.observedMagic = readU16(buf + 0);
    }
    if (len >= 3) {
        local.observedVersion = buf[2];
    }
    if (len >= 4) {
        local.observedMsgType = buf[3];
    }
    if (len >= kPacketHeaderBytes) {
        local.declaredPayloadLen = buf[42];
    }

    if (len < kPacketHeaderBytes + kPacketCrcBytes) {
        return finish(PacketDecodeStatus::TOO_SHORT, false);
    }
    if (len > kMaxPacketBytes) {
        return finish(PacketDecodeStatus::TOO_LONG, false);
    }
    if (local.observedMagic != kPacketMagic) {
        return finish(PacketDecodeStatus::INVALID_MAGIC, false);
    }
    if (local.observedVersion != kProtocolVersion) {
        return finish(PacketDecodeStatus::WRONG_PROTOCOL_VERSION, false);
    }
    const uint8_t payloadLen = buf[42];
    if (payloadLen > kMaxMeshPayload || len != kPacketHeaderBytes + payloadLen + kPacketCrcBytes) {
        return finish(PacketDecodeStatus::WRONG_PAYLOAD_LEN, false);
    }

    local.expectedCrc = computeCrc16Ccitt(buf, kPacketHeaderBytes + payloadLen);
    local.actualCrc   = readU16(buf + kPacketHeaderBytes + payloadLen);
    if (local.expectedCrc != local.actualCrc) {
        return finish(PacketDecodeStatus::CRC16_FAIL, false);
    }

    outPkt = MeshPacket{};
    outPkt.magic       = local.observedMagic;
    outPkt.version     = buf[2];
    outPkt.msgType     = static_cast<MeshMsgType>(buf[3]);
    outPkt.originId    = readU64(buf + 4);
    outPkt.finalDestId = readU64(buf + 12);
    outPkt.prevHopId   = readU64(buf + 20);
    outPkt.nextHopId   = readU64(buf + 28);
    outPkt.packetId    = readU32(buf + 36);
    outPkt.hopCount    = buf[40];
    outPkt.maxHops     = buf[41];
    outPkt.payloadLen  = payloadLen;
    if (payloadLen > 0) {
        std::memcpy(outPkt.payload, buf + kPacketHeaderBytes, payloadLen);
    }
    return finish(PacketDecodeStatus::OK, true);
}

bool decodePacket(const uint8_t* buf, size_t len, MeshPacket& outPkt) {
    return decodePacketDetailed(buf, len, outPkt, nullptr);
}

bool encodeGatewayBeacon(const GatewayBeaconPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    if (!out || maxOut < 4) {
        return false;
    }
    writeU32(out, p.gatewaySeq);
    outLen = 4;
    return true;
}

bool decodeGatewayBeacon(const uint8_t* in, size_t len, GatewayBeaconPayload& out) {
    if (!in || len < 4) {
        return false;
    }
    out.gatewaySeq = readU32(in);
    return true;
}

bool encodePoleBeacon(const PoleBeaconPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    if (!out || maxOut < 11) {
        return false;
    }
    writeU64(out + 0, p.parentId);
    out[8]  = p.hopCount;
    out[9]  = p.pathScore;
    out[10] = p.regState;
    outLen = 11;
    return true;
}

bool decodePoleBeacon(const uint8_t* in, size_t len, PoleBeaconPayload& out) {
    if (!in || len < 11) {
        return false;
    }
    out.parentId  = readU64(in + 0);
    out.hopCount  = in[8];
    out.pathScore = in[9];
    out.regState  = in[10];
    return true;
}

bool encodeDiscoveryReport(const DiscoveryReportPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    const uint8_t candCount = p.candidateCount > kMaxCandidatesInRpt ? kMaxCandidatesInRpt : p.candidateCount;
    const size_t needed = 35 + static_cast<size_t>(candCount) * 13;
    if (!out || maxOut < needed || needed > kMaxMeshPayload) {
        return false;
    }
    writeU64(out + 0, p.poleId);
    writeU64(out + 8, p.selectedParentId);
    writeU64(out + 16, p.backupParentId);
    out[24] = p.hopCount;
    writeU16(out + 25, static_cast<uint16_t>(p.parentRssi));
    out[27] = static_cast<uint8_t>(p.parentSnrX4);
    out[28] = p.parentLinkScore;
    out[29] = p.pathScore;
    writeU16(out + 30, static_cast<uint16_t>(p.directGwRssi));
    out[32] = static_cast<uint8_t>(p.directGwSnrX4);
    out[33] = p.directGwScore;
    out[34] = candCount;

    size_t off = 35;
    for (uint8_t i = 0; i < candCount; ++i) {
        writeU64(out + off + 0, p.candidates[i].nodeId);
        out[off + 8] = p.candidates[i].hopCount;
        out[off + 9] = p.candidates[i].linkScore;
        writeU16(out + off + 10, static_cast<uint16_t>(p.candidates[i].rssi));
        out[off + 12] = static_cast<uint8_t>(p.candidates[i].snrX4);
        off += 13;
    }
    outLen = static_cast<uint8_t>(needed);
    return true;
}

bool decodeDiscoveryReport(const uint8_t* in, size_t len, DiscoveryReportPayload& out) {
    if (!in || len < 35) {
        return false;
    }
    const uint8_t candCount = in[34];
    if (candCount > kMaxCandidatesInRpt || len < 35 + static_cast<size_t>(candCount) * 13) {
        return false;
    }
    out = DiscoveryReportPayload{};
    out.poleId           = readU64(in + 0);
    out.selectedParentId = readU64(in + 8);
    out.backupParentId   = readU64(in + 16);
    out.hopCount         = in[24];
    out.parentRssi       = static_cast<int16_t>(readU16(in + 25));
    out.parentSnrX4      = static_cast<int8_t>(in[27]);
    out.parentLinkScore  = in[28];
    out.pathScore        = in[29];
    out.directGwRssi     = static_cast<int16_t>(readU16(in + 30));
    out.directGwSnrX4    = static_cast<int8_t>(in[32]);
    out.directGwScore    = in[33];
    out.candidateCount   = candCount;

    size_t off = 35;
    for (uint8_t i = 0; i < candCount; ++i) {
        out.candidates[i].nodeId    = readU64(in + off + 0);
        out.candidates[i].hopCount  = in[off + 8];
        out.candidates[i].linkScore = in[off + 9];
        out.candidates[i].rssi      = static_cast<int16_t>(readU16(in + off + 10));
        out.candidates[i].snrX4     = static_cast<int8_t>(in[off + 12]);
        off += 13;
    }
    return true;
}

bool encodeRouteAssign(const RouteAssignPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    if (!out || maxOut < 13) {
        return false;
    }
    out[0] = p.regState;
    writeU64(out + 1, p.assignedParentId);
    writeU32(out + 9, p.epoch);
    outLen = 13;
    return true;
}

bool decodeRouteAssign(const uint8_t* in, size_t len, RouteAssignPayload& out) {
    if (!in || len < 13) {
        return false;
    }
    out.regState         = in[0];
    out.assignedParentId = readU64(in + 1);
    out.epoch            = readU32(in + 9);
    return true;
}

bool encodeRouteAssignAck(const RouteAssignAckPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    if (!out || maxOut < 23) {
        return false;
    }
    writeU64(out + 0, p.poleId);
    writeU64(out + 8, p.appliedParentId);
    writeU32(out + 16, p.routeEpoch);
    out[20] = p.appliedRegState;
    out[21] = p.hopCount;
    out[22] = p.routeApplyOk;
    outLen = 23;
    return true;
}

bool decodeRouteAssignAck(const uint8_t* in, size_t len, RouteAssignAckPayload& out) {
    if (!in || len < 23) {
        return false;
    }
    out.poleId          = readU64(in + 0);
    out.appliedParentId = readU64(in + 8);
    out.routeEpoch      = readU32(in + 16);
    out.appliedRegState = in[20];
    out.hopCount        = in[21];
    out.routeApplyOk    = in[22];
    return true;
}

bool encodeMeshPing(const MeshPingPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    if (!out || maxOut < 8) {
        return false;
    }
    writeU32(out + 0, p.nonce);
    writeU32(out + 4, p.timestampMs);
    outLen = 8;
    return true;
}

bool decodeMeshPing(const uint8_t* in, size_t len, MeshPingPayload& out) {
    if (!in || len < 8) {
        return false;
    }
    out.nonce       = readU32(in + 0);
    out.timestampMs = readU32(in + 4);
    return true;
}

bool encodeMeshPong(const MeshPongPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    if (!out || maxOut < 21) {
        return false;
    }
    writeU32(out + 0, p.nonce);
    writeU32(out + 4, p.echoTimeMs);
    writeU64(out + 8, p.parentId);
    out[16] = p.hopCount;
    writeU16(out + 17, static_cast<uint16_t>(p.rssi));
    out[19] = static_cast<uint8_t>(p.snrX4);
    out[20] = p.linkScore;
    outLen = 21;
    return true;
}

bool decodeMeshPong(const uint8_t* in, size_t len, MeshPongPayload& out) {
    if (!in || len < 21) {
        return false;
    }
    out.nonce      = readU32(in + 0);
    out.echoTimeMs = readU32(in + 4);
    out.parentId   = readU64(in + 8);
    out.hopCount   = in[16];
    out.rssi       = static_cast<int16_t>(readU16(in + 17));
    out.snrX4      = static_cast<int8_t>(in[19]);
    out.linkScore  = in[20];
    return true;
}

bool encodeHeartbeat(const HeartbeatPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    if (!out || maxOut < kHeartbeatLegacyLen) {
        return false;
    }
    const uint16_t rDeciV =
        (p.voltageStatus == static_cast<uint8_t>(VoltageSensorStatus::VALID))
            ? p.voltageDeciV
            : 0;
    writeU64(out + 0, p.poleId);
    writeU64(out + 8, p.parentId);
    out[16] = p.hopCount;
    writeU16(out + 17, static_cast<uint16_t>(p.parentRssi));
    out[19] = static_cast<uint8_t>(p.parentSnrX4);
    out[20] = p.linkScore;
    out[21] = p.relayState;
    out[22] = p.voltageStatus;
    writeU16(out + 23, rDeciV);
    writeU32(out + 25, p.lastValidVoltAgeSec);
    writeU32(out + 29, p.lastExecutedSeq);
    out[33] = static_cast<uint8_t>((p.timeValid ? 1 : 0) | (p.schedEnabled ? 2 : 0));

    if (p.hasThreePhaseExt && p.extVersion == kHeartbeatExtV1Version) {
        if (maxOut < kHeartbeatExtV1Len) {
            return false;
        }
        const uint16_t yDeciV =
            (p.yVoltageStatus == static_cast<uint8_t>(VoltageSensorStatus::VALID))
                ? p.yVoltageDeciV
                : 0;
        const uint16_t bDeciV =
            (p.bVoltageStatus == static_cast<uint8_t>(VoltageSensorStatus::VALID))
                ? p.bVoltageDeciV
                : 0;
        out[34] = kHeartbeatExtV1Version;
        out[35] = p.yVoltageStatus;
        writeU16(out + 36, yDeciV);
        writeU32(out + 38, p.yLastValidVoltAgeSec);
        out[42] = p.bVoltageStatus;
        writeU16(out + 43, bDeciV);
        writeU32(out + 45, p.bLastValidVoltAgeSec);
        outLen = kHeartbeatExtV1Len;
        return true;
    }

    outLen = kHeartbeatLegacyLen;
    return true;
}

bool decodeHeartbeat(const uint8_t* in, size_t len, HeartbeatPayload& out) {
    if (!in || len < kHeartbeatLegacyLen) {
        return false;
    }
    out = HeartbeatPayload{};
    out.poleId              = readU64(in + 0);
    out.parentId            = readU64(in + 8);
    out.hopCount            = in[16];
    out.parentRssi          = static_cast<int16_t>(readU16(in + 17));
    out.parentSnrX4         = static_cast<int8_t>(in[19]);
    out.linkScore           = in[20];
    out.relayState          = in[21];
    out.voltageStatus       = in[22];
    out.voltageDeciV        = (out.voltageStatus == static_cast<uint8_t>(VoltageSensorStatus::VALID))
                                  ? readU16(in + 23)
                                  : 0;
    out.lastValidVoltAgeSec = readU32(in + 25);
    out.lastExecutedSeq     = readU32(in + 29);
    out.timeValid           = (in[33] & 1) != 0 ? 1 : 0;
    out.schedEnabled        = (in[33] & 2) != 0 ? 1 : 0;

    // Default Y/B phases to UNCALIBRATED / unavailable unless valid v1 extension is present
    out.hasThreePhaseExt     = false;
    out.extMalformed         = false;
    out.extVersion           = 0;
    out.yVoltageStatus       = static_cast<uint8_t>(VoltageSensorStatus::UNCALIBRATED);
    out.yVoltageDeciV        = 0;
    out.yLastValidVoltAgeSec = 0xFFFFFFFFUL;
    out.bVoltageStatus       = static_cast<uint8_t>(VoltageSensorStatus::UNCALIBRATED);
    out.bVoltageDeciV        = 0;
    out.bLastValidVoltAgeSec = 0xFFFFFFFFUL;

    if (len == kHeartbeatLegacyLen) {
        return true;
    }

    const uint8_t extVer = in[34];
    if (extVer == kHeartbeatExtV1Version) {
        if (len != kHeartbeatExtV1Len) {
            out.extMalformed = true;
            return true; // Reject malformed extension safely while keeping 34-byte R prefix
        }
        const uint8_t yStatus = in[35];
        const uint8_t bStatus = in[42];
        const uint8_t maxKnownStatus = static_cast<uint8_t>(VoltageSensorStatus::INVALID_PIN);
        if (yStatus > maxKnownStatus || bStatus > maxKnownStatus) {
            out.extMalformed = true;
            return true; // Reject malformed extension status values safely
        }
        out.hasThreePhaseExt     = true;
        out.extVersion           = kHeartbeatExtV1Version;
        out.yVoltageStatus       = yStatus;
        out.yVoltageDeciV        = (yStatus == static_cast<uint8_t>(VoltageSensorStatus::VALID))
                                       ? readU16(in + 36)
                                       : 0;
        out.yLastValidVoltAgeSec = readU32(in + 38);
        out.bVoltageStatus       = bStatus;
        out.bVoltageDeciV        = (bStatus == static_cast<uint8_t>(VoltageSensorStatus::VALID))
                                       ? readU16(in + 43)
                                       : 0;
        out.bLastValidVoltAgeSec = readU32(in + 45);
        return true;
    }

    // Unknown future extension version: preserve 34B compatibility, mark Y/B unavailable
    out.extMalformed = true;
    return true;
}

bool encodeChildStatus(const ChildStatusPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    if (!out || maxOut < 21) {
        return false;
    }
    writeU64(out + 0, p.childPoleId);
    writeU64(out + 8, p.parentPoleId);
    out[16] = p.eventCode;
    writeU32(out + 17, p.msSinceLastHeard);
    outLen = 21;
    return true;
}

bool decodeChildStatus(const uint8_t* in, size_t len, ChildStatusPayload& out) {
    if (!in || len < 21) {
        return false;
    }
    out.childPoleId      = readU64(in + 0);
    out.parentPoleId     = readU64(in + 8);
    out.eventCode        = in[16];
    out.msSinceLastHeard = readU32(in + 17);
    return true;
}

bool encodeTimeSyncReq(const TimeSyncReqPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    if (!out || maxOut < 12) {
        return false;
    }
    writeU64(out + 0, p.poleId);
    writeU32(out + 8, p.reqNonce);
    outLen = 12;
    return true;
}

bool decodeTimeSyncReq(const uint8_t* in, size_t len, TimeSyncReqPayload& out) {
    if (!in || len < 12) {
        return false;
    }
    out.poleId   = readU64(in + 0);
    out.reqNonce = readU32(in + 8);
    return true;
}

bool encodeTimeSyncResp(const TimeSyncRespPayload& p, uint8_t* out, size_t maxOut, uint8_t& outLen) {
    if (!out || maxOut < 13) {
        return false;
    }
    writeU32(out + 0, p.reqNonce);
    writeU32(out + 4, p.unixEpochSec);
    writeU32(out + 8, static_cast<uint32_t>(p.tzOffsetSec));
    out[12] = p.timeValid;
    outLen = 13;
    return true;
}

bool decodeTimeSyncResp(const uint8_t* in, size_t len, TimeSyncRespPayload& out) {
    if (!in || len < 13) {
        return false;
    }
    out.reqNonce     = readU32(in + 0);
    out.unixEpochSec = readU32(in + 4);
    out.tzOffsetSec  = static_cast<int32_t>(readU32(in + 8));
    out.timeValid    = in[12];
    return true;
}

bool wrapRouteEnvelope(const std::vector<uint64_t>& routeHops,
                       const uint8_t* inner,
                       uint8_t innerLen,
                       uint8_t* out,
                       size_t maxOut,
                       uint8_t& outLen) {
    if (!out || routeHops.empty() || routeHops.size() > kMaxMeshHops) {
        return false;
    }
    if (innerLen > 0 && !inner) {
        return false;
    }
    const size_t needed = 3 + routeHops.size() * 8 + innerLen;
    if (maxOut < needed || needed > kMaxMeshPayload) {
        return false;
    }
    out[0] = static_cast<uint8_t>(routeHops.size());
    out[1] = 0; // routeCursor starts at first hop
    out[2] = innerLen;
    size_t off = 3;
    for (uint64_t hop : routeHops) {
        writeU64(out + off, hop);
        off += 8;
    }
    if (innerLen > 0) {
        std::memcpy(out + off, inner, innerLen);
    }
    outLen = static_cast<uint8_t>(needed);
    return true;
}

bool unwrapRouteEnvelope(const uint8_t* in, size_t len, RouteEnvelope& out) {
    if (!in || len < 3) {
        return false;
    }
    const uint8_t routeLen    = in[0];
    const uint8_t routeCursor = in[1];
    const uint8_t innerLen    = in[2];
    if (routeLen == 0 || routeLen > kMaxMeshHops || routeCursor >= routeLen) {
        return false;
    }
    const size_t expected = 3 + static_cast<size_t>(routeLen) * 8 + innerLen;
    if (len != expected || innerLen > kMaxMeshPayload) {
        return false;
    }
    out = RouteEnvelope{};
    out.routeLen    = routeLen;
    out.routeCursor = routeCursor;
    out.innerLen    = innerLen;
    size_t off = 3;
    for (uint8_t i = 0; i < routeLen; ++i) {
        out.hops[i] = readU64(in + off);
        off += 8;
    }
    if (innerLen > 0) {
        std::memcpy(out.innerPayload, in + off, innerLen);
    }
    return true;
}

bool advanceRouteEnvelope(RouteEnvelope& env, uint64_t& outNextHopId) {
    if (env.routeCursor + 1 >= env.routeLen) {
        return false;
    }
    ++env.routeCursor;
    outNextHopId = env.hops[env.routeCursor];
    return true;
}

bool PacketDeduplicator::seenAndRecord(uint64_t originId, uint32_t packetId) {
    for (size_t i = 0; i < kCacheSize; ++i) {
        if (entries_[i].valid &&
            entries_[i].originId == originId &&
            entries_[i].packetId == packetId) {
            return true;
        }
    }
    entries_[writeIdx_].originId = originId;
    entries_[writeIdx_].packetId = packetId;
    entries_[writeIdx_].valid    = true;
    writeIdx_ = (writeIdx_ + 1) % kCacheSize;
    return false;
}

void PacketDeduplicator::clear() {
    for (size_t i = 0; i < kCacheSize; ++i) {
        entries_[i] = Entry{};
    }
    writeIdx_ = 0;
}

} // namespace mesh
} // namespace mscb
