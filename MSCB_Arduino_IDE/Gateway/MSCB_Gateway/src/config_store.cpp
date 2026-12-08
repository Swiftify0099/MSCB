#include "config_store.h"
#include "app_config.h"
#include "mesh_protocol.h"
#include "secure_mesh.h"

#include <cctype>
#include <cstdio>
#include <cstring>

namespace mscb {

ValidationResult validateWifiSsid(const std::string& ssid) {
    ValidationResult res{true, ""};
    if (ssid.size() < config::kMinSsidLen || ssid.size() > config::kMaxSsidLen) {
        res.ok = false;
        std::snprintf(res.error, sizeof(res.error),
                      "SSID must be between %u and %u bytes.",
                      static_cast<unsigned>(config::kMinSsidLen),
                      static_cast<unsigned>(config::kMaxSsidLen));
        return res;
    }
    for (unsigned char ch : ssid) {
        if (ch < 0x20 || ch == 0x7F) {
            res.ok = false;
            std::snprintf(res.error, sizeof(res.error),
                          "SSID contains invalid control characters.");
            return res;
        }
    }
    return res;
}

ValidationResult validateWifiPassword(const std::string& password) {
    ValidationResult res{true, ""};
    // Empty password is allowed for open Wi-Fi; otherwise WPA/WPA2/WPA3 requires 8..63 ASCII chars (or 64 hex PSK)
    if (password.empty()) {
        return res;
    }
    if (password.size() == 64) {
        for (unsigned char ch : password) {
            if (!std::isxdigit(ch)) {
                res.ok = false;
                std::snprintf(res.error, sizeof(res.error),
                              "64-char Wi-Fi PSK must be hexadecimal, or use 8-63 character passphrase.");
                return res;
            }
        }
        return res;
    }
    if (password.size() < config::kMinWpaPassLen || password.size() > config::kMaxWpaPassLen) {
        res.ok = false;
        std::snprintf(res.error, sizeof(res.error),
                      "Password must be empty (open network) or %u-%u characters.",
                      static_cast<unsigned>(config::kMinWpaPassLen),
                      static_cast<unsigned>(config::kMaxWpaPassLen));
        return res;
    }
    for (unsigned char ch : password) {
        if (ch < 0x20 || ch == 0x7F) {
            res.ok = false;
            std::snprintf(res.error, sizeof(res.error),
                          "Password contains invalid control characters.");
            return res;
        }
    }
    return res;
}

ValidationResult validateBotToken(const std::string& token) {
    ValidationResult res{true, ""};
    if (token.empty() || token.size() > config::kMaxBotTokenLen) {
        res.ok = false;
        std::snprintf(res.error, sizeof(res.error), "Bot token length is invalid.");
        return res;
    }
    const size_t colonPos = token.find(':');
    if (colonPos == std::string::npos || colonPos == 0 || colonPos + 10 >= token.size()) {
        res.ok = false;
        std::snprintf(res.error, sizeof(res.error), "Bot token must match <bot_id>:<secret> format.");
        return res;
    }
    for (size_t i = 0; i < colonPos; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(token[i]))) {
            res.ok = false;
            std::snprintf(res.error, sizeof(res.error), "Bot token prefix must be numeric.");
            return res;
        }
    }
    for (unsigned char ch : token) {
        if (std::isspace(ch)) {
            res.ok = false;
            std::snprintf(res.error, sizeof(res.error), "Bot token must not contain whitespace.");
            return res;
        }
    }
    return res;
}

ValidationResult validateAdminChatId(const std::string& chatId) {
    ValidationResult res{true, ""};
    if (chatId.empty() || chatId.size() > config::kMaxChatIdLen) {
        res.ok = false;
        std::snprintf(res.error, sizeof(res.error), "Admin chat ID length is invalid.");
        return res;
    }
    size_t startIdx = 0;
    if (chatId[0] == '-') {
        if (chatId.size() == 1) {
            res.ok = false;
            std::snprintf(res.error, sizeof(res.error), "Admin chat ID is incomplete.");
            return res;
        }
        startIdx = 1;
    }
    for (size_t i = startIdx; i < chatId.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(chatId[i]))) {
            res.ok = false;
            std::snprintf(res.error, sizeof(res.error), "Admin chat ID must be a numeric integer.");
            return res;
        }
    }
    return res;
}

ValidationResult validateMeshKeyHex(const std::string& hexKey) {
    ValidationResult res{true, ""};
    if (hexKey.size() != 32) {
        res.ok = false;
        std::snprintf(res.error, sizeof(res.error), "AES-128 Mesh Key must be 32 hexadecimal characters.");
        return res;
    }
    for (unsigned char ch : hexKey) {
        if (!std::isxdigit(ch)) {
            res.ok = false;
            std::snprintf(res.error, sizeof(res.error), "Mesh Key contains non-hex characters.");
            return res;
        }
    }
    return res;
}

std::string redactSecret(const std::string& secret) {
    if (secret.empty()) {
        return "<unset>";
    }
    return "<configured>";
}

namespace {
std::string trimAsciiWhitespace(const std::string& s) {
    size_t start = 0;
    while (start < s.size() &&
           (s[start] == ' ' || s[start] == '\t' || s[start] == '\v' || s[start] == '\f' || s[start] == '\r')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start &&
           (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\v' || s[end - 1] == '\f' || s[end - 1] == '\r')) {
        --end;
    }
    return s.substr(start, end - start);
}

bool startsWithPrefix(const std::string& s, const char* prefix) {
    const size_t n = std::strlen(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}
} // namespace

#if __cplusplus < 201703L
constexpr size_t SerialLineParser::kMaxLineBytes;
#endif

SerialParseEvent SerialLineParser::feedChar(char ch, std::string& outLine) {
    outLine.clear();
    if (ch == '\0') {
        return SerialParseEvent::NONE;
    }
    if (ch == '\r') {
        return SerialParseEvent::NONE;
    }
    if (ch == '\n') {
        if (overflowed_) {
            buffer_.clear();
            overflowed_ = false;
            return SerialParseEvent::LINE_OVERFLOW;
        }
        const std::string trimmed = trimAsciiWhitespace(buffer_);
        buffer_.clear();
        if (trimmed.empty()) {
            return SerialParseEvent::NONE;
        }
        outLine = trimmed;
        return SerialParseEvent::COMMAND_READY;
    }
    if (!overflowed_ && buffer_.size() < kMaxLineBytes) {
        buffer_.push_back(ch);
    } else {
        overflowed_ = true;
    }
    return SerialParseEvent::NONE;
}

void SerialLineParser::reset() {
    buffer_.clear();
    overflowed_ = false;
}

std::string classifySerialCommandVerb(const std::string& trimmedLine) {
    if (trimmedLine == "SHOW_CONFIG") return "SHOW_CONFIG";
    if (trimmedLine == "SHOW_RELAY_DIAG") return "SHOW_RELAY_DIAG";
    if (trimmedLine == "SHOW_LORA_DIAG") return "SHOW_LORA_DIAG";
    if (trimmedLine == "CLEAR_WIFI") return "CLEAR_WIFI";
    if (trimmedLine == "CLEAR_CONFIG") return "CLEAR_CONFIG";
    if (startsWithPrefix(trimmedLine, "SET_WIFI ") || trimmedLine == "SET_WIFI") return "SET_WIFI";
    if (startsWithPrefix(trimmedLine, "SET_TOKEN ") || trimmedLine == "SET_TOKEN") return "SET_TOKEN";
    if (startsWithPrefix(trimmedLine, "SET_ADMIN ") || trimmedLine == "SET_ADMIN") return "SET_ADMIN";
    if (startsWithPrefix(trimmedLine, "SET_GWID ") || trimmedLine == "SET_GWID") return "SET_GWID";
    if (startsWithPrefix(trimmedLine, "SET_MESH_KEY ") || trimmedLine == "SET_MESH_KEY") return "SET_MESH_KEY";
    if (startsWithPrefix(trimmedLine, "SET_TZ ") || trimmedLine == "SET_TZ") return "SET_TZ";
    if (startsWithPrefix(trimmedLine, "SET_GW_OTA_URL ") || trimmedLine == "SET_GW_OTA_URL") return "SET_GW_OTA_URL";
    if (startsWithPrefix(trimmedLine, "SET_POLE_OTA_URL ") || trimmedLine == "SET_POLE_OTA_URL") return "SET_POLE_OTA_URL";
    return "<UNRECOGNIZED>";
}

std::string formatSerialParserDiagnostic(const std::string& trimmedLine) {
    char buf[160];
    const std::string verb = classifySerialCommandVerb(trimmedLine);
    std::snprintf(buf,
                  sizeof(buf),
                  "[SerialParser] Complete command received: cmd=%s bytes=%lu (args redacted)",
                  verb.c_str(),
                  static_cast<unsigned long>(trimmedLine.size()));
    return std::string(buf);
}

std::string formatSerialOverflowDiagnostic(size_t maxLen) {
    char buf[128];
    std::snprintf(buf,
                  sizeof(buf),
                  "[SerialParser] ERROR: Serial command exceeded max buffer (%lu bytes); line discarded.",
                  static_cast<unsigned long>(maxLen));
    return std::string(buf);
}

std::string formatProvisionConfigLine(const GatewayConfig& cfg) {
    const std::string fp = cfg.hasMeshKey()
        ? security::computeKeyFingerprintFromHex(cfg.meshAesKeyHex)
        : "NONE";
    const char* wifiSource = cfg.wifiCredSource.empty() ? "UNSET" : cfg.wifiCredSource.c_str();
    char buf[448];
    std::snprintf(buf,
                  sizeof(buf),
                  "[Provision] gw_id=%s ssid=%s wifi_source=%s pass=%s tg_token=%s tg_admin=%s mesh_key=%s %s KEY_FINGERPRINT=%s",
                  cfg.gatewayId.empty() ? "<unset>" : cfg.gatewayId.c_str(),
                  cfg.wifiSsid.empty() ? "<unset>" : cfg.wifiSsid.c_str(),
                  wifiSource,
                  redactSecret(cfg.wifiPassword).c_str(),
                  redactSecret(cfg.telegramBotToken).c_str(),
                  cfg.telegramAdminChatId.empty() ? "<unset>" : cfg.telegramAdminChatId.c_str(),
                  redactSecret(cfg.meshAesKeyHex).c_str(),
                  cfg.hasMeshKey() ? "KEY_PRESENT" : "KEY_MISSING",
                  fp.c_str());
    return std::string(buf);
}

std::string formatGatewayConfigLine(const GatewayRuntimeDiagSnapshot& snap) {
    char buf[768];
    std::snprintf(buf,
                  sizeof(buf),
                  "[GatewayConfig] gw_id=%s fw=%s boot_session=%s reset_reason=%s brownout=%s config_store=%s "
                  "pole_registry=%s(active=%lu,pending=%lu,deleted=%lu) "
                  "lora=%s lora_detail=\"%s\" %s KEY_FINGERPRINT=%s %s NONCE_FAILURE_REASON=%s "
                  "ota_boot_state=%s(%s) ota_failure_reason=\"%s\" gw_health=%s",
                  snap.gatewayId.empty() ? "<unset>" : snap.gatewayId.c_str(),
                  snap.firmwareVersion.empty() ? "<unset>" : snap.firmwareVersion.c_str(),
                  snap.bootSessionId.empty() ? "B0-00000000" : snap.bootSessionId.c_str(),
                  snap.resetReason.empty() ? "UNKNOWN" : snap.resetReason.c_str(),
                  snap.brownoutDetected ? "YES" : "NO",
                  snap.configStoreOk ? "OK" : "FAILED",
                  snap.poleRegistryOk ? "OK" : "FAILED",
                  static_cast<unsigned long>(snap.registryActiveCount),
                  static_cast<unsigned long>(snap.registryPendingCount),
                  static_cast<unsigned long>(snap.registryDeletedCount),
                  snap.loraState.empty() ? "INIT_FAILED" : snap.loraState.c_str(),
                  snap.loraDetail.empty() ? "NONE" : snap.loraDetail.c_str(),
                  snap.keyPresent ? "KEY_PRESENT" : "KEY_MISSING",
                  snap.keyFingerprint.empty() ? "NONE" : snap.keyFingerprint.c_str(),
                  snap.nonceManagerReady ? "NONCE_MANAGER_READY" : "NONCE_MANAGER_FAILED",
                  snap.nonceFailureReason.empty() ? "NONE" : snap.nonceFailureReason.c_str(),
                  snap.otaBootState.empty() ? "UNINITIALIZED" : snap.otaBootState.c_str(),
                  snap.otaImageState.empty() ? "UNKNOWN" : snap.otaImageState.c_str(),
                  snap.otaFailureReason.empty() ? "NONE" : snap.otaFailureReason.c_str(),
                  snap.localHealthState.empty() ? "DEGRADED" : snap.localHealthState.c_str());
    return std::string(buf);
}

std::string formatGatewayMeshDiagLine(const GatewayRuntimeDiagSnapshot& snap) {
    char buf[1024];
    std::snprintf(buf,
                  sizeof(buf),
                  "[GatewayMeshDiag] %s KEY_FINGERPRINT=%s %s NONCE_FAILURE_REASON=%s "
                  "sec_ready=%s lora_ready=%s lora=\"%s\" "
                  "beacon_tx=%lu discovery_rx=%lu discovery_fail=%lu new_pending=%lu "
                  "reg_persist_fail=%lu tg_notice_ok=%lu tg_notice_fail=%lu "
                  "cmd_tx=%lu cmd_retry=%lu cmd_timeout=%lu ack_rx=%lu ack_auth_fail=%lu ack_unmatched=%lu "
                  "route_assign_sent=%lu route_assign_ack_rx=%lu route_assign_timeout=%lu route_assign_ack_mismatch=%lu "
                  "route_dup_suppressed=%lu tg_p1_q=%lu tg_p2_q=%lu tg_p3_q=%lu tg_getupdates_delay_ms=%lu",
                  snap.keyPresent ? "KEY_PRESENT" : "KEY_MISSING",
                  snap.keyFingerprint.empty() ? "NONE" : snap.keyFingerprint.c_str(),
                  snap.nonceManagerReady ? "NONCE_MANAGER_READY" : "NONCE_MANAGER_FAILED",
                  snap.nonceFailureReason.empty() ? "NONE" : snap.nonceFailureReason.c_str(),
                  snap.secReady ? "YES" : "NO",
                  snap.loraReady ? "YES" : "NO",
                  snap.loraDetail.empty() ? "NONE" : snap.loraDetail.c_str(),
                  static_cast<unsigned long>(snap.beaconTxCount),
                  static_cast<unsigned long>(snap.discoveryRxCount),
                  static_cast<unsigned long>(snap.discoveryFailCount),
                  static_cast<unsigned long>(snap.newPendingCount),
                  static_cast<unsigned long>(snap.registryPersistFailCount),
                  static_cast<unsigned long>(snap.tgNoticeOkCount),
                  static_cast<unsigned long>(snap.tgNoticeFailCount),
                  static_cast<unsigned long>(snap.cmdTxCount),
                  static_cast<unsigned long>(snap.cmdRetryCount),
                  static_cast<unsigned long>(snap.cmdTimeoutCount),
                  static_cast<unsigned long>(snap.ackRxCount),
                  static_cast<unsigned long>(snap.ackAuthFailCount),
                  static_cast<unsigned long>(snap.ackUnmatchedCount),
                  static_cast<unsigned long>(snap.routeAssignSentCount),
                  static_cast<unsigned long>(snap.routeAssignAckRxCount),
                  static_cast<unsigned long>(snap.routeAssignTimeoutCount),
                  static_cast<unsigned long>(snap.routeAssignAckMismatchCount),
                  static_cast<unsigned long>(snap.routeAssignDuplicateSuppressedCount),
                  static_cast<unsigned long>(snap.tgP1QueueDepth),
                  static_cast<unsigned long>(snap.tgP2QueueDepth),
                  static_cast<unsigned long>(snap.tgP3QueueDepth),
                  static_cast<unsigned long>(snap.tgGetUpdatesDelayMs));
    return std::string(buf);
}

const char* gatewayBeaconStageToString(GatewayBeaconStage stage) {
    switch (stage) {
        case GatewayBeaconStage::NOT_SCHEDULED:
            return "NOT_SCHEDULED";
        case GatewayBeaconStage::BLOCKED_BOOT_VALIDATION:
            return "BLOCKED_BOOT_VALIDATION";
        case GatewayBeaconStage::RADIO_NOT_READY:
            return "RADIO_NOT_READY";
        case GatewayBeaconStage::BLOCKED_TX_PACER:
            return "BLOCKED_TX_PACER";
        case GatewayBeaconStage::PACKET_ENCODE_FAILED:
            return "PACKET_ENCODE_FAILED";
        case GatewayBeaconStage::LORA_TX_FAILED:
            return "LORA_TX_FAILED";
        case GatewayBeaconStage::LOCAL_TX_SUCCEEDED:
            return "LOCAL_TX_SUCCEEDED";
        default:
            return "UNKNOWN";
    }
}

GatewayBeaconScheduler::GatewayBeaconScheduler(uint32_t intervalMs,
                                               uint32_t retryAfterFailMs)
    : intervalMs_(intervalMs > 0 ? intervalMs : kDefaultIntervalMs),
      retryAfterFailMs_(retryAfterFailMs) {}

void GatewayBeaconScheduler::reset() {
    const uint32_t iv = intervalMs_;
    const uint32_t rt = retryAfterFailMs_;
    *this = GatewayBeaconScheduler(iv, rt);
}

void GatewayBeaconScheduler::noteBootValidationBlocked() {
    currentState_ = GatewayBeaconStage::BLOCKED_BOOT_VALIDATION;
    if (attemptCount_ == 0) {
        lastTxResult_ = GatewayBeaconStage::BLOCKED_BOOT_VALIDATION;
    }
    lastFailureReason_ = "BLOCKED_BOOT_VALIDATION";
}

bool GatewayBeaconScheduler::isDue(uint32_t nowMs) const {
    if (lastAttemptFailed_ && hasLastFail_ && (nowMs - lastFailMs_) < retryAfterFailMs_) {
        return false;
    }
    if (!hasLastSuccess_) {
        return true;
    }
    return (nowMs - lastSuccessMs_) >= intervalMs_;
}

bool GatewayBeaconScheduler::evaluatePollDecision(bool radioReady,
                                                  bool pacerAllowed,
                                                  uint32_t nowMs) {
    if (!radioReady) {
        ++blockedRadioCount_;
        currentState_ = GatewayBeaconStage::RADIO_NOT_READY;
        if (attemptCount_ == 0) {
            lastTxResult_ = GatewayBeaconStage::RADIO_NOT_READY;
        }
        lastFailureReason_ = "RADIO_NOT_READY";
        return false;
    }
    if (!isDue(nowMs)) {
        currentState_ = GatewayBeaconStage::NOT_SCHEDULED;
        return false;
    }
    if (!pacerAllowed) {
        ++blockedPacerCount_;
        currentState_ = GatewayBeaconStage::BLOCKED_TX_PACER;
        if (attemptCount_ == 0) {
            lastTxResult_ = GatewayBeaconStage::BLOCKED_TX_PACER;
        }
        lastFailureReason_ = "BLOCKED_TX_PACER";
        return false;
    }
    return true;
}

uint32_t GatewayBeaconScheduler::beginAttempt() {
    ++attemptCount_;
    ++beaconSeq_;
    lastSeq_ = beaconSeq_;
    return lastSeq_;
}

void GatewayBeaconScheduler::recordEncodeResult(bool encodeOk, uint32_t nowMs) {
    if (encodeOk) {
        ++encodeOkCount_;
        return;
    }
    ++encodeFailCount_;
    ++txFailCount_;
    hasLastFail_ = true;
    lastFailMs_ = nowMs;
    lastAttemptFailed_ = true;
    lastTxAttemptMs_ = nowMs;
    currentState_ = GatewayBeaconStage::PACKET_ENCODE_FAILED;
    lastTxResult_ = GatewayBeaconStage::PACKET_ENCODE_FAILED;
    lastFailureReason_ = "PACKET_ENCODE_FAILED";
    lastHardFailureReason_ = "PACKET_ENCODE_FAILED";
    lastRadioTxDetail_ = "PACKET_ENCODE_FAILED";
}

void GatewayBeaconScheduler::recordTxResult(bool txOk,
                                            uint32_t nowMs,
                                            const char* txFailDetail) {
    lastTxAttemptMs_ = nowMs;
    if (txOk) {
        ++txOkCount_;
        hasLastSuccess_ = true;
        lastSuccessMs_ = nowMs;
        lastAttemptFailed_ = false;
        currentState_ = GatewayBeaconStage::LOCAL_TX_SUCCEEDED;
        lastTxResult_ = GatewayBeaconStage::LOCAL_TX_SUCCEEDED;
        lastRadioTxDetail_ = "OK";
        lastFailureReason_ = (txFailCount_ == 0) ? "NONE" : lastHardFailureReason_;
    } else {
        ++txFailCount_;
        hasLastFail_ = true;
        lastFailMs_ = nowMs;
        lastAttemptFailed_ = true;
        currentState_ = GatewayBeaconStage::LORA_TX_FAILED;
        lastTxResult_ = GatewayBeaconStage::LORA_TX_FAILED;
        lastFailureReason_ = "LORA_TX_FAILED";
        lastHardFailureReason_ = "LORA_TX_FAILED";
        lastRadioTxDetail_ = (txFailDetail && txFailDetail[0] != '\0') ? txFailDetail : "LORA_TX_FAILED";
    }
}

namespace {

const char* gwMsgTypeToString(uint8_t msgType) {
    switch (static_cast<mesh::MeshMsgType>(msgType)) {
        case mesh::MeshMsgType::GATEWAY_BEACON:   return "GATEWAY_BEACON";
        case mesh::MeshMsgType::POLE_BEACON:      return "POLE_BEACON";
        case mesh::MeshMsgType::DISCOVERY_REPORT: return "DISCOVERY_REPORT";
        case mesh::MeshMsgType::ROUTE_ASSIGN:     return "ROUTE_ASSIGN";
        case mesh::MeshMsgType::RELAY_CMD:        return "RELAY_CMD";
        case mesh::MeshMsgType::RELAY_ACK:        return "RELAY_ACK";
        case mesh::MeshMsgType::HEARTBEAT:        return "HEARTBEAT";
        case mesh::MeshMsgType::CHILD_STATUS:     return "CHILD_STATUS";
        case mesh::MeshMsgType::MESH_PING:        return "MESH_PING";
        case mesh::MeshMsgType::MESH_PONG:        return "MESH_PONG";
        case mesh::MeshMsgType::TIME_SYNC_REQ:    return "TIME_SYNC_REQ";
        case mesh::MeshMsgType::TIME_SYNC_RESP:   return "TIME_SYNC_RESP";
        case mesh::MeshMsgType::SCHEDULE_SET:     return "SCHEDULE_SET";
        case mesh::MeshMsgType::SCHEDULE_ACK:     return "SCHEDULE_ACK";
        case mesh::MeshMsgType::OTA_META:         return "OTA_META";
        case mesh::MeshMsgType::OTA_CHUNK:        return "OTA_CHUNK";
        case mesh::MeshMsgType::OTA_STATUS:       return "OTA_STATUS";
        case mesh::MeshMsgType::OTA_VERIFY_ACK:   return "OTA_VERIFY_ACK";
        case mesh::MeshMsgType::ROUTE_ASSIGN_ACK: return "ROUTE_ASSIGN_ACK";
        default:                                  return "UNKNOWN";
    }
}

} // namespace

std::string formatGatewayLoraDiagLine(const GatewayRuntimeDiagSnapshot& snap) {
    const std::string protoCompat = mesh::formatProtocolCompatSummary();
    const std::string lastDiscPoleStr =
        (snap.hasLastDiscovery && snap.lastDiscoveryPoleId > 0)
            ? mesh::formatNodeId(snap.lastDiscoveryPoleId)
            : "NONE";
    const char* lastRxTypeStr = snap.hasLastRxMsg ? gwMsgTypeToString(snap.lastRxMsgType) : "NONE";
    const char* nonceReasonStr = snap.nonceFailureReason.empty()
        ? (snap.nonceManagerReady ? "NONE" : "UNINITIALIZED")
        : snap.nonceFailureReason.c_str();
    char buf[4096];
    std::snprintf(buf,
                  sizeof(buf),
                  "[GatewayLoraDiag] fw_version=%s boot_session=%s reset_reason=%s protocol_version=%u protocol_compat=%s "
                  "gateway_lora_ready=%s lora_detail=\"%s\" gateway_boot_state=%s gateway_normal_loop_active=%s "
                  "gateway_mesh_poll_count=%lu gateway_pins=NSS:%d,RST:%d,DIO0:%d,SCK:%d,MISO:%d,MOSI:%d "
                  "gateway_radio_frequency_hz=%ld gateway_radio_sf=%u gateway_radio_bw_hz=%ld "
                  "gateway_radio_cr=4/%u gateway_radio_preamble=%u gateway_radio_crc=%s gateway_radio_tx_dbm=%u "
                  "gateway_radio_sync_word=0x%02X gateway_radio_header=%s "
                  "beacon_scheduler_state=%s beacon_attempt_count=%lu beacon_encode_ok=%lu "
                  "beacon_tx_ok=%lu beacon_tx_fail=%lu beacon_pacer_blocked=%lu beacon_last_seq=%lu "
                  "beacon_last_tx_result=%s beacon_last_tx_ms=%lu "
                  "last_beacon_sequence=%lu last_beacon_tx_timestamp=%lu last_beacon_tx_status=%s "
                  "mesh_tx_count=%lu tx_fail_count=%lu raw_rx_packet_count=%lu raw_rx_byte_count=%lu "
                  "mesh_rx_count=%lu packet_decode_ok=%lu packet_decode_fail=%lu protocol_rejection_count=%lu "
                  "wrong_protocol_version_count=%lu invalid_packet_len_count=%lu invalid_magic_count=%lu app_crc16_fail_count=%lu "
                  "duplicate_packet_count=%lu auth_fail_count=%lu last_rx_packet_type=%s last_rx_rssi=%d last_rx_snr=%.2f "
                  "discovery_rx_count=%lu discovery_accepted_count=%lu discovery_rejected_count=%lu "
                  "registry_update_ok_count=%lu registry_update_fail_count=%lu "
                  "last_discovery_pole_id=%s last_discovery_rssi=%d last_discovery_snr=%.2f "
                  "route_assign_sent=%lu route_assign_ack_rx=%lu route_assign_timeout=%lu route_assign_ack_mismatch=%lu "
                  "ra_ack_stale=%lu ra_ack_dup=%lu ra_ack_malformed=%lu "
                  "route_dup_suppressed=%lu route_recovery=%lu ra_q=%lu ra_await=%lu "
                  "cmd_tx=%lu cmd_retry=%lu cmd_timeout=%lu ack_rx=%lu ack_auth_fail=%lu ack_unmatched=%lu "
                  "%s KEY_FINGERPRINT=%s %s NONCE_FAILURE_REASON=%s "
                  "tg_p1_q=%lu tg_p2_q=%lu tg_p3_q=%lu tg_poll_ms=%lu tg_getupdates_delay_ms=%lu tg_max_getupdates_delay_ms=%lu tg_delivery_fail=%lu "
                  "gw_REG_VERSION=0x%02X gw_REG_OP_MODE=0x%02X gw_REG_IRQ_FLAGS=0x%02X "
                  "gw_rx_done_irq=%lu gw_crc_error_irq=%lu gw_zero_byte_pkt=%lu gw_trunc_fifo=%lu gw_spi_ver_err=%lu gw_mode_drift_rec=%lu "
                  "last_rejection_reason=\"%s\" last_rejection_ms=%lu last_failure_reason=%s radio_tx_detail=%s",
                  snap.firmwareVersion.empty() ? "UNKNOWN" : snap.firmwareVersion.c_str(),
                  snap.bootSessionId.empty() ? "B0-00000000" : snap.bootSessionId.c_str(),
                  snap.resetReason.empty() ? "UNKNOWN" : snap.resetReason.c_str(),
                  static_cast<unsigned>(snap.protocolVersion),
                  protoCompat.c_str(),
                  snap.loraReady ? "YES" : "NO",
                  snap.loraDetail.empty() ? "NONE" : snap.loraDetail.c_str(),
                  snap.localHealthState.empty() ? "UNKNOWN" : snap.localHealthState.c_str(),
                  snap.normalLoopActive ? "YES" : "NO",
                  static_cast<unsigned long>(snap.meshPollCount),
                  static_cast<int>(snap.pinNss),
                  static_cast<int>(snap.pinRst),
                  static_cast<int>(snap.pinDio0),
                  static_cast<int>(snap.pinSck),
                  static_cast<int>(snap.pinMiso),
                  static_cast<int>(snap.pinMosi),
                  snap.radioFrequencyHz,
                  static_cast<unsigned>(snap.radioSpreadingFactor),
                  snap.radioBandwidthHz,
                  static_cast<unsigned>(snap.radioCodingRateDenom),
                  static_cast<unsigned>(snap.radioPreambleSymbols),
                  snap.radioCrcEnabled ? "ON" : "OFF",
                  static_cast<unsigned>(snap.radioTxPowerDbm),
                  static_cast<unsigned>(snap.radioSyncWord),
                  snap.radioImplicitHeader ? "IMPLICIT" : "EXPLICIT",
                  snap.beaconSchedulerState.empty() ? "NOT_SCHEDULED" : snap.beaconSchedulerState.c_str(),
                  static_cast<unsigned long>(snap.beaconAttemptCount),
                  static_cast<unsigned long>(snap.beaconEncodeOkCount),
                  static_cast<unsigned long>(snap.beaconTxCount),
                  static_cast<unsigned long>(snap.beaconTxFailCount),
                  static_cast<unsigned long>(snap.beaconBlockedPacerCount),
                  static_cast<unsigned long>(snap.beaconLastSeq),
                  snap.beaconLastTxResult.empty() ? "NOT_SCHEDULED" : snap.beaconLastTxResult.c_str(),
                  static_cast<unsigned long>(snap.beaconLastTxMs),
                  static_cast<unsigned long>(snap.beaconLastSeq),
                  static_cast<unsigned long>(snap.beaconLastTxMs),
                  snap.beaconLastTxResult.empty() ? "NOT_SCHEDULED" : snap.beaconLastTxResult.c_str(),
                  static_cast<unsigned long>(snap.meshTxCount),
                  static_cast<unsigned long>(snap.txFailCount),
                  static_cast<unsigned long>(snap.rawRxPacketCount),
                  static_cast<unsigned long>(snap.rawRxByteCount),
                  static_cast<unsigned long>(snap.meshRxCount),
                  static_cast<unsigned long>(snap.packetDecodeOkCount),
                  static_cast<unsigned long>(snap.packetDecodeFailCount),
                  static_cast<unsigned long>(snap.protocolRejectionCount),
                  static_cast<unsigned long>(snap.wrongProtocolVersionCount),
                  static_cast<unsigned long>(snap.invalidPacketLenCount),
                  static_cast<unsigned long>(snap.decodeInvalidMagicCount),
                  static_cast<unsigned long>(snap.decodeCrc16FailCount),
                  static_cast<unsigned long>(snap.duplicatePacketCount),
                  static_cast<unsigned long>(snap.authFailCount),
                  lastRxTypeStr,
                  static_cast<int>(snap.lastRxRssi),
                  static_cast<double>(snap.lastRxSnrDb),
                  static_cast<unsigned long>(snap.discoveryRxCount),
                  static_cast<unsigned long>(snap.discoveryAcceptedCount),
                  static_cast<unsigned long>(snap.discoveryRejectedCount),
                  static_cast<unsigned long>(snap.registryUpdateOkCount),
                  static_cast<unsigned long>(snap.registryUpdateFailCount),
                  lastDiscPoleStr.c_str(),
                  static_cast<int>(snap.lastDiscoveryRssi),
                  static_cast<double>(snap.lastDiscoverySnrDb),
                  static_cast<unsigned long>(snap.routeAssignSentCount),
                  static_cast<unsigned long>(snap.routeAssignAckRxCount),
                  static_cast<unsigned long>(snap.routeAssignTimeoutCount),
                  static_cast<unsigned long>(snap.routeAssignAckMismatchCount),
                  static_cast<unsigned long>(snap.routeAssignAckStaleCount),
                  static_cast<unsigned long>(snap.routeAssignAckDuplicateCount),
                  static_cast<unsigned long>(snap.routeAssignAckMalformedCount),
                  static_cast<unsigned long>(snap.routeAssignDuplicateSuppressedCount),
                  static_cast<unsigned long>(snap.routeAssignRecoveryCount),
                  static_cast<unsigned long>(snap.routeAssignQueueDepth),
                  static_cast<unsigned long>(snap.routeAssignAwaitingAckCount),
                  static_cast<unsigned long>(snap.cmdTxCount),
                  static_cast<unsigned long>(snap.cmdRetryCount),
                  static_cast<unsigned long>(snap.cmdTimeoutCount),
                  static_cast<unsigned long>(snap.ackRxCount),
                  static_cast<unsigned long>(snap.ackAuthFailCount),
                  static_cast<unsigned long>(snap.ackUnmatchedCount),
                  snap.keyPresent ? "KEY_PRESENT" : "KEY_MISSING",
                  snap.keyFingerprint.empty() ? "NONE" : snap.keyFingerprint.c_str(),
                  snap.nonceManagerReady ? "NONCE_MANAGER_READY" : "NONCE_MANAGER_FAILED",
                  nonceReasonStr,
                  static_cast<unsigned long>(snap.tgP1QueueDepth),
                  static_cast<unsigned long>(snap.tgP2QueueDepth),
                  static_cast<unsigned long>(snap.tgP3QueueDepth),
                  static_cast<unsigned long>(snap.tgPollDurationMs),
                  static_cast<unsigned long>(snap.tgGetUpdatesDelayMs),
                  static_cast<unsigned long>(snap.tgMaxGetUpdatesDelayMs),
                  static_cast<unsigned long>(snap.tgDeliveryFailCount),
                  static_cast<unsigned>(snap.sx1278.liveRegVersion),
                  static_cast<unsigned>(snap.sx1278.liveRegOpMode),
                  static_cast<unsigned>(snap.sx1278.liveRegIrqFlags),
                  static_cast<unsigned long>(snap.sx1278.rxDoneIrqCount),
                  static_cast<unsigned long>(snap.sx1278.crcErrorIrqCount),
                  static_cast<unsigned long>(snap.sx1278.zeroBytePacketCount),
                  static_cast<unsigned long>(snap.sx1278.truncatedSpiFifoReadCount),
                  static_cast<unsigned long>(snap.sx1278.spiVersionMismatchCount),
                  static_cast<unsigned long>(snap.sx1278.modeDriftRecoveryCount),
                  snap.lastRejectionReason.empty() ? "NONE" : snap.lastRejectionReason.c_str(),
                  static_cast<unsigned long>(snap.lastRejectionMs),
                  snap.lastFailureReason.empty() ? "NONE" : snap.lastFailureReason.c_str(),
                  snap.lastRadioTxDetail.empty() ? "NONE" : snap.lastRadioTxDetail.c_str());
    return std::string(buf);
}

std::string formatGatewayDiscoveryDiagLine(const GatewayRuntimeDiagSnapshot& snap) {
    const std::string lastPoleStr = snap.hasLastDiscovery
        ? mesh::formatNodeId(snap.lastDiscoveryPoleId)
        : "NONE";
    char buf[640];
    std::snprintf(buf,
                  sizeof(buf),
                  "[GatewayDiscovery]\n"
                  "raw_rx=%lu\n"
                  "decode_ok=%lu\n"
                  "decode_fail=%lu\n"
                  "protocol_rejected=%lu\n"
                  "discovery_rx=%lu\n"
                  "discovery_accepted=%lu\n"
                  "discovery_rejected=%lu\n"
                  "new_pending=%lu\n"
                  "updated_pending=%lu\n"
                  "updated_active=%lu\n"
                  "redetected_deleted=%lu\n"
                  "registry_persist_ok=%lu\n"
                  "registry_persist_fail=%lu\n"
                  "last_pole_id=%s\n"
                  "last_rejection_reason=%s",
                  static_cast<unsigned long>(snap.rawRxPacketCount),
                  static_cast<unsigned long>(snap.packetDecodeOkCount),
                  static_cast<unsigned long>(snap.packetDecodeFailCount),
                  static_cast<unsigned long>(snap.protocolRejectionCount),
                  static_cast<unsigned long>(snap.discoveryRxCount),
                  static_cast<unsigned long>(snap.discoveryAcceptedCount),
                  static_cast<unsigned long>(snap.discoveryRejectedCount),
                  static_cast<unsigned long>(snap.discoveryNewPendingCount),
                  static_cast<unsigned long>(snap.discoveryUpdatedPendingCount),
                  static_cast<unsigned long>(snap.discoveryUpdatedActiveCount),
                  static_cast<unsigned long>(snap.discoveryRedetectedDeletedCount),
                  static_cast<unsigned long>(snap.registryUpdateOkCount),
                  static_cast<unsigned long>(snap.registryUpdateFailCount),
                  lastPoleStr.c_str(),
                  snap.lastRejectionReason.empty() ? "NONE" : snap.lastRejectionReason.c_str());
    return std::string(buf);
}

std::string formatGatewayRouteDiagLine(const GatewayRuntimeDiagSnapshot& snap) {
    char buf[1024];
    std::snprintf(buf,
                  sizeof(buf),
                  "[GatewayRouteDiag] boot_session=%s reset_reason=%s interrupted_ra=%lu "
                  "route_assign_sent=%lu route_assign_ack_rx=%lu "
                  "route_assign_timeout=%lu route_assign_ack_mismatch=%lu "
                  "ra_ack_stale=%lu ra_ack_dup=%lu ra_ack_malformed=%lu "
                  "dup_suppressed=%lu recovery=%lu notice_dedup_suppressed=%lu "
                  "ra_q=%lu awaiting_ack=%lu mesh_buf=%lu mesh_coalesced=%lu mesh_cancelled=%lu mesh_dropped=%lu",
                  snap.bootSessionId.empty() ? "B0-00000000" : snap.bootSessionId.c_str(),
                  snap.resetReason.empty() ? "UNKNOWN" : snap.resetReason.c_str(),
                  static_cast<unsigned long>(snap.interruptedRouteAssignCount),
                  static_cast<unsigned long>(snap.routeAssignSentCount),
                  static_cast<unsigned long>(snap.routeAssignAckRxCount),
                  static_cast<unsigned long>(snap.routeAssignTimeoutCount),
                  static_cast<unsigned long>(snap.routeAssignAckMismatchCount),
                  static_cast<unsigned long>(snap.routeAssignAckStaleCount),
                  static_cast<unsigned long>(snap.routeAssignAckDuplicateCount),
                  static_cast<unsigned long>(snap.routeAssignAckMalformedCount),
                  static_cast<unsigned long>(snap.routeAssignDuplicateSuppressedCount),
                  static_cast<unsigned long>(snap.routeAssignRecoveryCount),
                  static_cast<unsigned long>(snap.routeNoticeSuppressedCount),
                  static_cast<unsigned long>(snap.routeAssignQueueDepth),
                  static_cast<unsigned long>(snap.routeAssignAwaitingAckCount),
                  static_cast<unsigned long>(snap.meshNoticeBufferDepth),
                  static_cast<unsigned long>(snap.meshNoticeCoalescedCount),
                  static_cast<unsigned long>(snap.meshNoticeCancelledCount),
                  static_cast<unsigned long>(snap.meshNoticeDroppedCount));
    return std::string(buf);
}

std::string formatGatewayTelegramDiagLine(const GatewayRuntimeDiagSnapshot& snap) {
    char buf[768];
    std::snprintf(buf,
                  sizeof(buf),
                  "[GatewayTelegramDiag] p1_q=%lu p2_q=%lu p3_q=%lu "
                  "coalesced=%lu cancelled=%lu dropped=%lu delivery_fail=%lu "
                  "last_latency_ms=%lu max_latency_ms=%lu "
                  "last_poll_ms=%lu last_getupdates_delay_ms=%lu max_getupdates_delay_ms=%lu "
                  "notice_dispatch_ms=%lu max_notice_dispatch_ms=%lu",
                  static_cast<unsigned long>(snap.tgP1QueueDepth),
                  static_cast<unsigned long>(snap.tgP2QueueDepth),
                  static_cast<unsigned long>(snap.tgP3QueueDepth),
                  static_cast<unsigned long>(snap.tgNoticeCoalescedCount),
                  static_cast<unsigned long>(snap.tgNoticeCancelledCount),
                  static_cast<unsigned long>(snap.tgNoticeDroppedCount),
                  static_cast<unsigned long>(snap.tgDeliveryFailCount),
                  static_cast<unsigned long>(snap.tgLastNoticeLatencyMs),
                  static_cast<unsigned long>(snap.tgMaxNoticeLatencyMs),
                  static_cast<unsigned long>(snap.tgPollDurationMs),
                  static_cast<unsigned long>(snap.tgGetUpdatesDelayMs),
                  static_cast<unsigned long>(snap.tgMaxGetUpdatesDelayMs),
                  static_cast<unsigned long>(snap.tgNoticeDispatchDurationMs),
                  static_cast<unsigned long>(snap.tgMaxNoticeDispatchDurationMs));
    return std::string(buf);
}

std::string formatGatewayCmdLine(uint64_t targetPoleId,
                                 uint32_t commandId,
                                 uint32_t seq,
                                 const std::string& statusStr,
                                 uint8_t attemptCount,
                                 uint8_t maxAttempts,
                                 uint32_t poleTxCount,
                                 uint32_t poleAckCount,
                                 uint32_t poleTimeoutCount,
                                 const std::string& detail) {
    char buf[384];
    std::snprintf(buf,
                  sizeof(buf),
                  "[GatewayCmd] pole=%s cmd=#%lu seq=%lu status=%s attempts=%u/%u "
                  "pole_tx=%lu pole_ack=%lu pole_timeout=%lu detail=\"%s\"",
                  mesh::formatNodeId(targetPoleId).c_str(),
                  static_cast<unsigned long>(commandId),
                  static_cast<unsigned long>(seq),
                  statusStr.empty() ? "UNKNOWN" : statusStr.c_str(),
                  static_cast<unsigned>(attemptCount),
                  static_cast<unsigned>(maxAttempts),
                  static_cast<unsigned long>(poleTxCount),
                  static_cast<unsigned long>(poleAckCount),
                  static_cast<unsigned long>(poleTimeoutCount),
                  detail.empty() ? "NONE" : detail.c_str());
    return std::string(buf);
}

void GatewaySerialConsole::emitLine(const std::string& line) const {
    if (outCb_) {
        outCb_(line, outCtx_);
    }
}

bool GatewaySerialConsole::pollChar(char ch) {
    std::string line;
    const SerialParseEvent ev = parser_.feedChar(ch, line);
    if (ev == SerialParseEvent::LINE_OVERFLOW) {
        ++overflowCount_;
        emitLine(formatSerialOverflowDiagnostic(SerialLineParser::kMaxLineBytes));
        return false;
    }
    if (ev == SerialParseEvent::COMMAND_READY) {
        dispatchLine(line);
        return true;
    }
    return false;
}

size_t GatewaySerialConsole::pollBytes(const char* data, size_t len) {
    if (!data || len == 0) {
        return 0;
    }
    size_t executed = 0;
    for (size_t i = 0; i < len; ++i) {
        if (pollChar(data[i])) {
            ++executed;
        }
    }
    return executed;
}

void GatewaySerialConsole::dispatchLine(const std::string& trimmedLine) {
    const std::string trimmed = trimAsciiWhitespace(trimmedLine);
    if (trimmed.empty()) {
        return;
    }
    ++commandsProcessed_;
    emitLine(formatSerialParserDiagnostic(trimmed));

    if (trimmed == "SHOW_CONFIG") {
        ++showConfigCount_;
        const GatewayConfig emptyCfg{};
        emitLine(formatProvisionConfigLine(config_ ? *config_ : emptyCfg));
        if (showConfigDiagCb_) {
            showConfigDiagCb_(showConfigDiagCtx_);
        }
        return;
    }

    if (trimmed == "SHOW_RELAY_DIAG") {
        if (showRelayDiagCb_) {
            showRelayDiagCb_(showRelayDiagCtx_);
        } else {
            emitLine("[GatewayRelayDiag] Diagnostic callback unavailable.");
        }
        return;
    }

    if (trimmed == "SHOW_LORA_DIAG") {
        if (showLoraDiagCb_) {
            showLoraDiagCb_(showLoraDiagCtx_);
        } else if (showConfigDiagCb_) {
            showConfigDiagCb_(showConfigDiagCtx_);
        } else {
            emitLine("[GatewayLoraDiag] Diagnostic callback unavailable.");
        }
        return;
    }

    if (extraHandler_ && extraHandler_(trimmed, extraHandlerCtx_)) {
        return;
    }

    emitLine("[Provision] Commands: SET_WIFI <ssid>|<pass>, CLEAR_WIFI, CLEAR_CONFIG, SET_TOKEN <token>, SET_ADMIN <chat_id>, SET_MESH_KEY <32hex>, SET_GWID <id>, SHOW_CONFIG, SHOW_RELAY_DIAG, SHOW_LORA_DIAG");
}

#if !defined(MSCB_NATIVE_TEST)

ConfigStore::ConfigStore() {
    serialConsole_.setConfig(&config_);
    serialConsole_.setOutputCallback(&ConfigStore::serialPrintSink, this);
    serialConsole_.setExtraCommandHandler(&ConfigStore::handleSerialMutationThunk, this);
}

void ConfigStore::serialPrintSink(const std::string& line, void*) {
    Serial.println(line.c_str());
}

bool ConfigStore::handleSerialMutationThunk(const std::string& line, void* ctx) {
    if (!ctx) {
        return false;
    }
    return static_cast<ConfigStore*>(ctx)->handleSerialMutation(line);
}

namespace {
constexpr char kKeyGatewayId[]   = "gw_id";
constexpr char kKeyWifiSsid[]    = "wifi_ssid";
constexpr char kKeyWifiPass[]    = "wifi_pass";
constexpr char kKeyTgToken[]     = "tg_token";
constexpr char kKeyTgAdmin[]     = "tg_admin";
constexpr char kKeyMeshKey[]     = "mesh_key";
constexpr char kKeyBootEpoch[]   = "boot_epoch";
constexpr char kKeyTzOffset[]    = "tz_off";
constexpr char kKeyGwOtaUrl[]    = "gw_ota_url";
constexpr char kKeyPoleOtaUrl[]  = "pl_ota_url";
constexpr char kKeyGwOtaPend[]   = "gw_ota_pnd";
constexpr char kKeyGwOtaTpart[]  = "gw_ota_tp";
constexpr char kKeyGwOtaRb[]     = "gw_ota_rb";
} // namespace

std::string ConfigStore::deriveDefaultGatewayId() const {
    const uint64_t mac = ESP.getEfuseMac();
    char buf[24];
    std::snprintf(buf, sizeof(buf), "MSCB-GW-%04X", static_cast<unsigned>((mac >> 32) & 0xFFFF));
    return std::string(buf);
}

bool ConfigStore::begin() {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        Serial.println("[Config] ERROR: Failed to open NVS Preferences namespace.");
        return false;
    }

    String gwId  = prefs.getString(kKeyGatewayId, "");
    String ssid  = prefs.getString(kKeyWifiSsid, "");
    String pass  = prefs.getString(kKeyWifiPass, "");
    String token = prefs.getString(kKeyTgToken, "");
    String admin = prefs.getString(kKeyTgAdmin, "");
    String meshK = prefs.getString(kKeyMeshKey, "");
    uint32_t epoch = prefs.getUInt(kKeyBootEpoch, 0) + 1;
    prefs.putUInt(kKeyBootEpoch, epoch);

    bool corruptMeshKeyInNvs = false;
    if (!meshK.isEmpty() && !validateMeshKeyHex(meshK.c_str()).ok) {
        corruptMeshKeyInNvs = true;
        meshK = "";
        Serial.println("[Config] ERROR: Stored mesh_key in NVS is malformed/corrupt; ignoring.");
    }

    // Optional build-time bootstrap (only when NVS has no stored entry yet)
    if (gwId.isEmpty()) {
        gwId = strlen(MSCB_GATEWAY_ID) > 0 ? String(MSCB_GATEWAY_ID) : String(deriveDefaultGatewayId().c_str());
        prefs.putString(kKeyGatewayId, gwId);
    }
    const bool compileDefaultWifiPresent = (strlen(MSCB_DEFAULT_WIFI_SSID) > 0);
    std::string wifiSource = "UNSET";
    if (!ssid.isEmpty()) {
        wifiSource = "NVS_PERSISTED";
    } else if (compileDefaultWifiPresent) {
        ssid = MSCB_DEFAULT_WIFI_SSID;
        pass = MSCB_DEFAULT_WIFI_PASSWORD;
        prefs.putString(kKeyWifiSsid, ssid);
        prefs.putString(kKeyWifiPass, pass);
        wifiSource = "COMPILE_TIME_SECRETS";
    }
    if (token.isEmpty() && strlen(MSCB_TELEGRAM_BOT_TOKEN) > 0) {
        token = MSCB_TELEGRAM_BOT_TOKEN;
        prefs.putString(kKeyTgToken, token);
    }
    if (admin.isEmpty() && strlen(MSCB_TELEGRAM_ADMIN_CHAT_ID) > 0) {
        admin = MSCB_TELEGRAM_ADMIN_CHAT_ID;
        prefs.putString(kKeyTgAdmin, admin);
    }
    if (!corruptMeshKeyInNvs && meshK.isEmpty() && strlen(MSCB_MESH_AES_KEY_HEX) > 0) {
        uint8_t bootKey[security::kAes128KeyBytes]{};
        bool provisioned = validateMeshKeyHex(MSCB_MESH_AES_KEY_HEX).ok &&
                           security::parseHexKey128(MSCB_MESH_AES_KEY_HEX, bootKey);
        if (provisioned) {
            if (!nonceStore_) {
                provisioned = false;
                lastMeshKeyNonceStatus_ = security::NonceManagerStatus::NVS_UNAVAILABLE;
                lastMeshKeyError_ = "NVS_UNAVAILABLE";
                Serial.println("[Config] ERROR: Nonce store unavailable; initial mesh key bootstrap blocked.");
            } else {
                security::NonceManager nm;
                nm.setStore(nonceStore_);
                provisioned = nm.provisionNewKey(mesh::kGatewayNodeId, bootKey, nullptr);
                lastMeshKeyNonceStatus_ = nm.status();
                lastMeshKeyError_ = security::NonceManager::statusToString(nm.status());
                if (!provisioned) {
                    Serial.printf("[Config] ERROR: Initial mesh nonce setup failed (%s); key not saved.\n",
                                  lastMeshKeyError_);
                }
            }
        }
        std::memset(bootKey, 0, sizeof(bootKey));
        if (provisioned) {
            const size_t kw = prefs.putString(kKeyMeshKey, MSCB_MESH_AES_KEY_HEX);
            const String rb = prefs.getString(kKeyMeshKey, "");
            if (kw > 0 && rb == MSCB_MESH_AES_KEY_HEX) {
                meshK = rb;
                lastMeshKeyNonceStatus_ = security::NonceManagerStatus::READY;
                lastMeshKeyError_ = "NONE";
            } else {
                meshK = "";
                lastMeshKeyNonceStatus_ = (kw == 0)
                    ? security::NonceManagerStatus::WRITE_FAILED
                    : security::NonceManagerStatus::READBACK_MISMATCH;
                lastMeshKeyError_ = (kw == 0) ? "NVS_WRITE_FAILED" : "NVS_READBACK_MISMATCH";
                Serial.printf("[Config] ERROR: Failed to persist/verify bootstrapped mesh key in NVS (%s).\n",
                              lastMeshKeyError_);
            }
        }
    }

    const int32_t tzOffsetSec = prefs.getInt(kKeyTzOffset, MSCB_DEFAULT_TZ_OFFSET_SEC);
    const String gwOtaUrl     = prefs.getString(kKeyGwOtaUrl, "");
    const String poleOtaUrl   = prefs.getString(kKeyPoleOtaUrl, "");
    const bool gwOtaPending   = prefs.getBool(kKeyGwOtaPend, false);
    const uint32_t gwOtaTpart = prefs.getUInt(kKeyGwOtaTpart, 0);
    const bool gwOtaRolledBk  = prefs.getBool(kKeyGwOtaRb, false);

    prefs.end();

    config_.gatewayId           = gwId.c_str();
    config_.wifiSsid            = ssid.c_str();
    config_.wifiPassword        = pass.c_str();
    config_.wifiCredSource      = wifiSource;
    config_.telegramBotToken    = token.c_str();
    config_.telegramAdminChatId = admin.c_str();
    config_.meshAesKeyHex       = meshK.c_str();
    config_.hasCorruptMeshKey   = corruptMeshKeyInNvs;
    config_.meshBootEpoch       = epoch;
    config_.tzOffsetSec         = tzOffsetSec;
    config_.gwOtaUrl            = gwOtaUrl.c_str();
    config_.poleOtaUrl          = poleOtaUrl.c_str();
    config_.gwOtaPendingVerify  = gwOtaPending;
    config_.gwOtaTargetPartAddr = gwOtaTpart;
    config_.gwOtaRolledBack     = gwOtaRolledBk;

    const std::string fp = config_.hasMeshKey()
        ? security::computeKeyFingerprintFromHex(config_.meshAesKeyHex)
        : "NONE";
    Serial.printf("[Config] Loaded NVS: gw_id=%s ssid=%s wifi_source=%s compile_default_wifi=%s pass=%s tg_token=%s tg_admin=%s mesh_key=%s %s KEY_FINGERPRINT=%s epoch=%lu\n",
                  config_.gatewayId.c_str(),
                  config_.wifiSsid.empty() ? "<unset>" : config_.wifiSsid.c_str(),
                  config_.wifiCredSource.c_str(),
                  compileDefaultWifiPresent ? "PRESENT" : "EMPTY",
                  redactSecret(config_.wifiPassword).c_str(),
                  redactSecret(config_.telegramBotToken).c_str(),
                  config_.telegramAdminChatId.empty() ? "<unset>" : config_.telegramAdminChatId.c_str(),
                  redactSecret(config_.meshAesKeyHex).c_str(),
                  config_.hasMeshKey() ? "KEY_PRESENT" : "KEY_MISSING",
                  fp.c_str(),
                  static_cast<unsigned long>(config_.meshBootEpoch));

    if (config_.wifiCredSource == "NVS_PERSISTED" && !compileDefaultWifiPresent) {
        Serial.printf("[Config] NOTICE: Using NVS-stored Wi-Fi SSID '%s' from a previous flash even though compile-time default SSID is EMPTY (\"\"). Code uploads do NOT erase NVS unless you send Serial 'CLEAR_WIFI' / 'CLEAR_CONFIG' or enable Arduino IDE 'Tools -> Erase All Flash Before Sketch Upload'.\n",
                      config_.wifiSsid.c_str());
    } else if (config_.wifiCredSource == "COMPILE_TIME_SECRETS") {
        Serial.printf("[Config] NOTICE: NVS Wi-Fi was empty and was seeded from compile-time secrets.h / build flags (SSID '%s').\n",
                      config_.wifiSsid.c_str());
    }

    if (!config_.hasWifiCredentials() || !config_.hasTelegramCredentials() || !config_.hasMeshKey()) {
        Serial.println("[Config] Provision via USB Serial: "
                       "SET_WIFI <ssid>|<pass>, CLEAR_WIFI, CLEAR_CONFIG, SET_TOKEN <token>, SET_ADMIN <chat_id>, SET_MESH_KEY <32hex>, SET_GWID <id>");
    }
    return true;
}

bool ConfigStore::saveWifiCredentials(const std::string& ssid, const std::string& password) {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    const size_t w1 = prefs.putString(kKeyWifiSsid, ssid.c_str());
    const size_t w2 = prefs.putString(kKeyWifiPass, password.c_str());
    prefs.end();
    if (w1 == 0 && !ssid.empty()) {
        return false;
    }
    if (w2 == 0 && !password.empty()) {
        return false;
    }
    config_.wifiSsid = ssid;
    config_.wifiPassword = password;
    config_.wifiCredSource = ssid.empty() ? "UNSET" : "RUNTIME_UPDATED";
    return true;
}

bool ConfigStore::saveWifiSsid(const std::string& ssid) {
    return saveWifiCredentials(ssid, config_.wifiPassword);
}

bool ConfigStore::saveWifiPassword(const std::string& password) {
    return saveWifiCredentials(config_.wifiSsid, password);
}

bool ConfigStore::clearWifiCredentials() {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    prefs.remove(kKeyWifiSsid);
    prefs.remove(kKeyWifiPass);
    const String rbSsid = prefs.getString(kKeyWifiSsid, "");
    const String rbPass = prefs.getString(kKeyWifiPass, "");
    prefs.end();
    if (!rbSsid.isEmpty() || !rbPass.isEmpty()) {
        return false;
    }
    config_.wifiSsid.clear();
    config_.wifiPassword.clear();
    config_.wifiCredSource = "UNSET";
    return true;
}

bool ConfigStore::clearAllConfig() {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    const uint32_t epoch = prefs.getUInt(kKeyBootEpoch, config_.meshBootEpoch);
    const bool cleared = prefs.clear();
    prefs.putUInt(kKeyBootEpoch, epoch);
    const std::string defaultGwId = deriveDefaultGatewayId();
    prefs.putString(kKeyGatewayId, defaultGwId.c_str());
    const String rbSsid = prefs.getString(kKeyWifiSsid, "");
    prefs.end();
    if (!cleared || !rbSsid.isEmpty()) {
        return false;
    }

    const uint32_t nextKeyRev = config_.meshKeyRevision + 1;
    config_ = GatewayConfig{};
    config_.gatewayId = defaultGwId;
    config_.wifiCredSource = "UNSET";
    config_.meshBootEpoch = epoch;
    config_.meshKeyRevision = nextKeyRev;
    config_.tzOffsetSec = MSCB_DEFAULT_TZ_OFFSET_SEC;
    lastMeshKeyNonceStatus_ = security::NonceManagerStatus::UNINITIALIZED;
    lastMeshKeyError_ = "NONE";
    return true;
}

bool ConfigStore::saveTelegramBotToken(const std::string& token) {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    const size_t written = prefs.putString(kKeyTgToken, token.c_str());
    prefs.end();
    if (written == 0 && !token.empty()) {
        return false;
    }
    config_.telegramBotToken = token;
    return true;
}

bool ConfigStore::saveTelegramAdminChatId(const std::string& chatId) {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    const size_t written = prefs.putString(kKeyTgAdmin, chatId.c_str());
    prefs.end();
    if (written == 0 && !chatId.empty()) {
        return false;
    }
    config_.telegramAdminChatId = chatId;
    return true;
}

bool ConfigStore::saveGatewayId(const std::string& gatewayId) {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    const size_t written = prefs.putString(kKeyGatewayId, gatewayId.c_str());
    prefs.end();
    if (written == 0 && !gatewayId.empty()) {
        return false;
    }
    config_.gatewayId = gatewayId;
    return true;
}

bool ConfigStore::saveMeshKeyHex(const std::string& hexKey) {
    lastMeshKeyNonceStatus_ = security::NonceManagerStatus::UNINITIALIZED;
    lastMeshKeyError_ = "INVALID_KEY_FORMAT";

    uint8_t newKey[security::kAes128KeyBytes]{};
    if (!security::parseHexKey128(hexKey, newKey)) {
        return false;
    }
    if (!nonceStore_) {
        std::memset(newKey, 0, sizeof(newKey));
        lastMeshKeyNonceStatus_ = security::NonceManagerStatus::NVS_UNAVAILABLE;
        lastMeshKeyError_ = "NVS_UNAVAILABLE";
        Serial.println("[Config] ERROR: Nonce store unavailable; refusing mesh key update.");
        return false;
    }

    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        std::memset(newKey, 0, sizeof(newKey));
        lastMeshKeyNonceStatus_ = security::NonceManagerStatus::NVS_UNAVAILABLE;
        lastMeshKeyError_ = "NVS_UNAVAILABLE";
        Serial.println("[Config] ERROR: Gateway NVS config namespace unavailable; refusing mesh key update.");
        return false;
    }
    prefs.end();

    uint8_t prevKey[security::kAes128KeyBytes]{};
    const bool hasPrev = !config_.meshAesKeyHex.empty() &&
                         security::parseHexKey128(config_.meshAesKeyHex, prevKey);
    security::NonceManager nm;
    nm.setStore(nonceStore_);
    const bool nonceOk = nm.provisionNewKey(mesh::kGatewayNodeId,
                                            newKey,
                                            hasPrev ? prevKey : nullptr);
    lastMeshKeyNonceStatus_ = nm.status();
    lastMeshKeyError_ = security::NonceManager::statusToString(nm.status());
    std::memset(newKey, 0, sizeof(newKey));
    std::memset(prevKey, 0, sizeof(prevKey));
    if (!nonceOk) {
        Serial.printf("[Config] ERROR: Mesh key nonce provisioning failed (%s).\n",
                      lastMeshKeyError_);
        return false;
    }

    if (!prefs.begin(config::kNvsNamespace, false)) {
        lastMeshKeyNonceStatus_ = security::NonceManagerStatus::NVS_UNAVAILABLE;
        lastMeshKeyError_ = "NVS_UNAVAILABLE";
        return false;
    }
    const size_t written = prefs.putString(kKeyMeshKey, hexKey.c_str());
    const String readback = prefs.getString(kKeyMeshKey, "");
    prefs.end();
    if (written == 0) {
        lastMeshKeyNonceStatus_ = security::NonceManagerStatus::WRITE_FAILED;
        lastMeshKeyError_ = "NVS_WRITE_FAILED";
        return false;
    }
    if (std::string(readback.c_str()) != hexKey) {
        lastMeshKeyNonceStatus_ = security::NonceManagerStatus::READBACK_MISMATCH;
        lastMeshKeyError_ = "NVS_READBACK_MISMATCH";
        return false;
    }

    config_.meshAesKeyHex = hexKey;
    config_.hasCorruptMeshKey = false;
    ++config_.meshKeyRevision;
    lastMeshKeyNonceStatus_ = security::NonceManagerStatus::READY;
    lastMeshKeyError_ = "NONE";
    return true;
}

bool ConfigStore::saveTzOffsetSec(int32_t offsetSec) {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    prefs.putInt(kKeyTzOffset, offsetSec);
    prefs.end();
    config_.tzOffsetSec = offsetSec;
    return true;
}

bool ConfigStore::saveGwOtaUrl(const std::string& url) {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    prefs.putString(kKeyGwOtaUrl, url.c_str());
    prefs.end();
    config_.gwOtaUrl = url;
    return true;
}

bool ConfigStore::savePoleOtaUrl(const std::string& url) {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    prefs.putString(kKeyPoleOtaUrl, url.c_str());
    prefs.end();
    config_.poleOtaUrl = url;
    return true;
}

bool ConfigStore::saveGwOtaPendingVerify(bool pending) {
    return saveGwOtaPendingState(pending, pending ? config_.gwOtaTargetPartAddr : 0);
}

bool ConfigStore::saveGwOtaPendingState(bool pending, uint32_t targetPartAddr) {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    prefs.putBool(kKeyGwOtaPend, pending);
    prefs.putUInt(kKeyGwOtaTpart, pending ? targetPartAddr : 0);
    const bool rbPend = prefs.getBool(kKeyGwOtaPend, !pending);
    const uint32_t rbPart = prefs.getUInt(kKeyGwOtaTpart, 0xFFFFFFFFUL);
    prefs.end();
    if (rbPend != pending || rbPart != (pending ? targetPartAddr : 0)) {
        return false;
    }
    config_.gwOtaPendingVerify  = pending;
    config_.gwOtaTargetPartAddr = pending ? targetPartAddr : 0;
    return true;
}

bool ConfigStore::saveGwOtaRolledBack(bool rolledBack) {
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    prefs.putBool(kKeyGwOtaRb, rolledBack);
    const bool rb = prefs.getBool(kKeyGwOtaRb, !rolledBack);
    prefs.end();
    if (rb != rolledBack) {
        return false;
    }
    config_.gwOtaRolledBack = rolledBack;
    return true;
}

void ConfigStore::pollSerialProvisioning() {
    while (Serial.available() > 0) {
        const char ch = static_cast<char>(Serial.read());
        serialConsole_.pollChar(ch);
    }
}

bool ConfigStore::handleSerialMutation(const std::string& trimmedLine) {
    String trimmed(trimmedLine.c_str());
    trimmed.trim();
    if (trimmed.isEmpty()) {
        return true;
    }

    if (trimmed.startsWith("SET_WIFI ")) {
        String payload = trimmed.substring(9);
        int sep = payload.indexOf('|');
        if (sep < 0) {
            Serial.println("[Provision] Usage: SET_WIFI <ssid>|<password>");
            return true;
        }
        std::string ssid = payload.substring(0, sep).c_str();
        std::string pass = payload.substring(sep + 1).c_str();
        auto vSsid = validateWifiSsid(ssid);
        auto vPass = validateWifiPassword(pass);
        if (!vSsid.ok) {
            Serial.printf("[Provision] Invalid SSID: %s\n", vSsid.error);
            return true;
        }
        if (!vPass.ok) {
            Serial.printf("[Provision] Invalid Password: %s\n", vPass.error);
            return true;
        }
        if (saveWifiCredentials(ssid, pass)) {
            Serial.printf("[Provision] Wi-Fi saved for SSID '%s'. Reboot or reconnect to apply.\n",
                          ssid.c_str());
        } else {
            Serial.println("[Provision] ERROR: Failed to write Wi-Fi NVS.");
        }
        return true;
    }

    if (trimmed.startsWith("SET_TOKEN ")) {
        std::string token = trimmed.substring(10).c_str();
        auto v = validateBotToken(token);
        if (!v.ok) {
            Serial.printf("[Provision] Invalid Bot Token: %s\n", v.error);
            return true;
        }
        if (saveTelegramBotToken(token)) {
            Serial.println("[Provision] Telegram Bot Token saved to NVS (redacted). Reboot to apply.");
        } else {
            Serial.println("[Provision] ERROR: Failed to save Bot Token.");
        }
        return true;
    }

    if (trimmed.startsWith("SET_ADMIN ")) {
        std::string admin = trimmed.substring(10).c_str();
        auto v = validateAdminChatId(admin);
        if (!v.ok) {
            Serial.printf("[Provision] Invalid Admin Chat ID: %s\n", v.error);
            return true;
        }
        if (saveTelegramAdminChatId(admin)) {
            Serial.printf("[Provision] Authorized Admin Chat ID '%s' saved to NVS.\n", admin.c_str());
        } else {
            Serial.println("[Provision] ERROR: Failed to save Admin Chat ID.");
        }
        return true;
    }

    if (trimmed.startsWith("SET_GWID ")) {
        std::string gwId = trimmed.substring(9).c_str();
        if (gwId.empty() || gwId.size() > config::kMaxGatewayIdLen) {
            Serial.println("[Provision] Invalid Gateway ID length.");
            return true;
        }
        if (saveGatewayId(gwId)) {
            Serial.printf("[Provision] Gateway ID saved: %s\n", gwId.c_str());
        }
        return true;
    }

    if (trimmed.startsWith("SET_MESH_KEY ")) {
        String arg = trimmed.substring(13);
        arg.trim();
        std::string hexKey = arg.c_str();
        auto v = validateMeshKeyHex(hexKey);
        if (!v.ok) {
            Serial.printf("[Provision] Invalid Mesh Key: %s\n", v.error);
            return true;
        }
        if (saveMeshKeyHex(hexKey)) {
            const std::string fp = security::computeKeyFingerprintFromHex(hexKey);
            bool liveReady = false;
            security::NonceManagerStatus liveStatus = lastMeshKeyNonceStatus_;
            std::string liveFp = fp;
            if (meshKeySyncCb_) {
                meshKeySyncCb_(meshKeySyncCtx_, liveReady, liveStatus, liveFp);
            } else {
                liveReady = true;
                liveStatus = security::NonceManagerStatus::READY;
            }
            if (liveReady && liveStatus == security::NonceManagerStatus::READY) {
                Serial.printf("[Provision] AES-128 Mesh Key saved to NVS (redacted): KEY_PRESENT KEY_FINGERPRINT=%s NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE\n",
                              liveFp.c_str());
            } else {
                Serial.printf("[Provision] ERROR: Mesh Key saved to NVS, but NonceManager activation failed: %s KEY_FINGERPRINT=%s NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=%s\n",
                              config_.hasMeshKey() ? "KEY_PRESENT" : "KEY_MISSING",
                              liveFp.c_str(),
                              security::NonceManager::statusToString(liveStatus));
            }
        } else {
            const std::string existingFp = config_.hasMeshKey()
                ? security::computeKeyFingerprintFromHex(config_.meshAesKeyHex)
                : "NONE";
            Serial.printf("[Provision] ERROR: Mesh Key rejected/not saved: %s KEY_FINGERPRINT=%s NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=%s\n",
                          config_.hasMeshKey() ? "KEY_PRESENT" : "KEY_MISSING",
                          existingFp.c_str(),
                          lastMeshKeyError_);
        }
        return true;
    }

    if (trimmed.startsWith("SET_TZ ")) {
        const long off = strtol(trimmed.substring(7).c_str(), nullptr, 10);
        if (off < -43200 || off > 50400) {
            Serial.println("[Provision] TZ offset must be between -43200 and +50400 seconds.");
            return true;
        }
        if (saveTzOffsetSec(static_cast<int32_t>(off))) {
            Serial.printf("[Provision] Timezone offset saved: %ld s\n", off);
        }
        return true;
    }

    if (trimmed.startsWith("SET_GW_OTA_URL ")) {
        std::string url = trimmed.substring(15).c_str();
        if (saveGwOtaUrl(url)) {
            Serial.println("[Provision] Gateway OTA URL saved.");
        }
        return true;
    }

    if (trimmed.startsWith("SET_POLE_OTA_URL ")) {
        std::string url = trimmed.substring(17).c_str();
        if (savePoleOtaUrl(url)) {
            Serial.println("[Provision] Pole OTA URL saved.");
        }
        return true;
    }

    if (trimmed == "CLEAR_WIFI") {
        if (clearWifiCredentials()) {
            Serial.println("[Provision] NVS Wi-Fi credentials cleared (wifi_source=UNSET). WifiManager will disconnect and clear driver STA cache; use SET_WIFI <ssid>|<pass> to reprovision.");
        } else {
            Serial.println("[Provision] ERROR: Failed to clear Wi-Fi credentials from NVS.");
        }
        return true;
    }

    if (trimmed == "CLEAR_CONFIG") {
        if (clearAllConfig()) {
            if (meshKeySyncCb_) {
                bool liveReady = false;
                security::NonceManagerStatus liveStatus = security::NonceManagerStatus::UNINITIALIZED;
                std::string liveFp = "NONE";
                meshKeySyncCb_(meshKeySyncCtx_, liveReady, liveStatus, liveFp);
            }
            Serial.println("[Provision] All NVS provisioning config cleared (Wi-Fi, Telegram token/admin, mesh key, OTA URLs; boot_epoch preserved). Note: if secrets.h still has defaults, empty NVS fields re-seed on next boot unless secrets.h is also cleared.");
        } else {
            Serial.println("[Provision] ERROR: Failed to clear NVS provisioning config.");
        }
        return true;
    }

    return false;
}

#endif // !MSCB_NATIVE_TEST

} // namespace mscb
