#include "telegram_router.h"

#include <cstdio>
#include <cstdlib>

namespace mscb {

bool OnlineNotificationTracker::shouldSend(bool wifiConnected,
                                           uint32_t sessionId,
                                           bool telegramVerified) const {
    if (!wifiConnected || !telegramVerified || sessionId == 0) {
        return false;
    }
    return sessionId != lastNotifiedSession_;
}

void OnlineNotificationTracker::markSent(uint32_t sessionId) {
    lastNotifiedSession_ = sessionId;
}

void OnlineNotificationTracker::reset() {
    lastNotifiedSession_ = 0;
}

bool TelegramRouter::isAuthorized(const std::string& chatId,
                                  const std::string& authorizedAdminChatId) const {
    if (authorizedAdminChatId.empty() || chatId.empty()) {
        return false;
    }
    return chatId == authorizedAdminChatId;
}

void TelegramRouter::resetInputState() {
    inputState_ = AdminInputState::NONE;
    stagedSsid_.clear();
    stagedPoleId_ = 0;
    stagedIsReregister_ = false;
    stagedPoleName_.clear();
    stagedPoleLoc_.clear();
    stagedParentId_ = mesh::kGatewayNodeId;
}

const PoleRecord* TelegramRouter::findPole(const RouterInputContext& ctx, uint64_t poleId) {
    for (const auto& p : ctx.poles) {
        if (p.poleId == poleId) {
            return &p;
        }
    }
    return nullptr;
}

std::vector<PoleRecord> TelegramRouter::collectDescendants(const RouterInputContext& ctx,
                                                             uint64_t rootParentId) {
    std::vector<PoleRecord> out;
    std::vector<uint64_t> queue;
    queue.push_back(rootParentId);

    size_t head = 0;
    while (head < queue.size() && out.size() < ctx.poles.size()) {
        const uint64_t curr = queue[head++];
        for (const auto& p : ctx.poles) {
            if (p.state != PoleRegState::ACTIVE || p.parentId != curr) {
                continue;
            }
            bool seen = (p.poleId == rootParentId);
            for (const auto& ex : out) {
                if (ex.poleId == p.poleId) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                out.push_back(p);
                queue.push_back(p.poleId);
            }
        }
    }
    return out;
}

const char* TelegramRouter::relayStateTag(uint8_t confirmedRelayState) {
    switch (confirmedRelayState) {
        case 1: return "ON";
        case 0: return "OFF";
        default: return "Unconfirmed";
    }
}

std::string TelegramRouter::describePoleLabel(const RouterInputContext& ctx, uint64_t nodeId) {
    if (nodeId == mesh::kGatewayNodeId) {
        return "GATEWAY (Direct)";
    }
    if (nodeId == 0) {
        return "<none>";
    }
    const PoleRecord* rec = findPole(ctx, nodeId);
    if (rec && !rec->name.empty()) {
        return rec->name + " [" + mesh::formatNodeId(nodeId) + "]";
    }
    return mesh::formatNodeId(nodeId);
}

bool TelegramRouter::parsePageSuffix(const std::string& text, const char* prefix, size_t& outPage) {
    const size_t prefixLen = std::char_traits<char>::length(prefix);
    if (text.rfind(prefix, 0) != 0) {
        return false;
    }
    const std::string tail = text.substr(prefixLen);
    if (tail.empty()) {
        return false;
    }
    outPage = static_cast<size_t>(std::strtoul(tail.c_str(), nullptr, 10));
    return true;
}

bool TelegramRouter::parseChildPageCallback(const std::string& text,
                                            uint64_t& outPoleId,
                                            size_t& outPage) {
    // Format: pg:chd:<12hex>:<page>
    if (text.rfind("pg:chd:", 0) != 0) {
        return false;
    }
    const std::string rest = text.substr(7);
    const size_t sep = rest.find(':');
    if (sep == std::string::npos || sep == 0) {
        return false;
    }
    if (!mesh::parseNodeId(rest.substr(0, sep), outPoleId)) {
        return false;
    }
    outPage = static_cast<size_t>(std::strtoul(rest.substr(sep + 1).c_str(), nullptr, 10));
    return true;
}

std::string TelegramRouter::buildMainMenuKeyboardJson() const {
    RouterInputContext emptyCtx;
    return buildMainMenuKeyboardJson(emptyCtx);
}

std::string TelegramRouter::buildMainMenuKeyboardJson(const RouterInputContext& ctx) const {
    size_t pendingCount = 0;
    size_t activeCount  = 0;
    size_t deletedCount = 0;
    for (const auto& p : ctx.poles) {
        if (p.state == PoleRegState::PENDING) ++pendingCount;
        else if (p.state == PoleRegState::ACTIVE) ++activeCount;
        else if (p.state == PoleRegState::DELETED) ++deletedCount;
    }

    char pndLabel[32], actLabel[32], delLabel[32];
    std::snprintf(pndLabel, sizeof(pndLabel), "Pending Poles (%u)", static_cast<unsigned>(pendingCount));
    std::snprintf(actLabel, sizeof(actLabel), "Pole Directory (%u)", static_cast<unsigned>(activeCount));
    std::snprintf(delLabel, sizeof(delLabel), "Deleted Poles (%u)", static_cast<unsigned>(deletedCount));

    const std::vector<telegram::MenuButtonItem> items = {
        {actLabel, "cmd:poles:0"},
        {"All Poles ON", "cmd:all_on"},
        {"All Poles OFF", "cmd:all_off"},
        {"Command Status", "cmd:cmds:0"},
        {pndLabel, "cmd:pending:0"},
        {delLabel, "cmd:deleted:0"},
        {"Mesh Topology", "cmd:mesh:0"},
        {"OTA Firmware Update", "cmd:ota"},
        {"Gateway Status", "cmd:status"},
        {"Wi-Fi Settings", "cmd:wifi"},
        {"LoRa Radio Info", "cmd:lora"}
    };
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:main:";
    opts.pageSize = 12;
    opts.columnsPerRow = 2;
    const auto res = telegram::TelegramPaginator::buildPage(items, 0, opts);
    return res.ok ? res.toInlineKeyboardJson() : "[]";
}

std::string TelegramRouter::buildOnlineNotificationText(const RouterInputContext& ctx) const {
    size_t activeCount = 0;
    size_t pendingCount = 0;
    for (const auto& p : ctx.poles) {
        if (p.state == PoleRegState::ACTIVE) ++activeCount;
        else if (p.state == PoleRegState::PENDING) ++pendingCount;
    }

    char buf[704];
    std::snprintf(buf, sizeof(buf),
                  "MSCB Gateway Online\n"
                  "Gateway ID: %s\n"
                  "Firmware: %s\n"
                  "Boot Session: %s (Reset: %s%s)\n"
                  "Wi-Fi SSID: %s\n"
                  "IP Address: %s\n"
                  "Signal: %ld dBm\n"
                  "LoRa: %s\n"
                  "Mesh Security: %s\n"
                  "Poles: %u Active, %u Pending",
                  ctx.gatewayId.c_str(),
                  ctx.firmwareVersion.c_str(),
                  ctx.bootSessionId.empty() ? "UNKNOWN" : ctx.bootSessionId.c_str(),
                  ctx.resetReason.empty() ? "UNKNOWN" : ctx.resetReason.c_str(),
                  ctx.brownoutDetected ? " - BROWNOUT DETECTED: inspect power supply!" : "",
                  ctx.currentSsid.c_str(),
                  ctx.currentIp.c_str(),
                  static_cast<long>(ctx.currentRssi),
                  ctx.loraSummary.c_str(),
                  ctx.meshSecurityReady ? "AES-128-GCM Active" : "Key Unprovisioned",
                  static_cast<unsigned>(activeCount),
                  static_cast<unsigned>(pendingCount));
    return std::string(buf);
}

RouterOutput TelegramRouter::buildMainMenu(const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "MSCB Smart Street Light Gateway\n"
                  "Gateway ID: %s\n"
                  "Firmware: %s\n"
                  "Select an operation:",
                  ctx.gatewayId.c_str(),
                  ctx.firmwareVersion.c_str());
    out.replyText = buf;
    out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
    return out;
}

RouterOutput TelegramRouter::buildStatusReply(const RouterInputContext& ctx) const {
    size_t activeCount = 0, pendingCount = 0, deletedCount = 0;
    for (const auto& p : ctx.poles) {
        if (p.state == PoleRegState::ACTIVE) ++activeCount;
        else if (p.state == PoleRegState::PENDING) ++pendingCount;
        else if (p.state == PoleRegState::DELETED) ++deletedCount;
    }

    RouterOutput out;
    out.shouldReply = true;
    char buf[860];
    std::snprintf(buf, sizeof(buf),
                  "Gateway Status\n"
                  "ID: %s\n"
                  "Firmware: %s\n"
                  "Boot Session: %s (Reset: %s%s)\n"
                  "Wi-Fi: %s\n"
                  "SSID: %s\n"
                  "IP: %s\n"
                  "RSSI: %ld dBm\n"
                  "Wi-Fi Uptime: %lu s (disconnects: %lu)\n"
                  "LoRa: %s\n"
                  "Mesh Security: %s\n"
                  "Poles: %u Active | %u Pending | %u Deleted\n"
                  "Free Heap: %lu bytes",
                  ctx.gatewayId.c_str(),
                  ctx.firmwareVersion.c_str(),
                  ctx.bootSessionId.empty() ? "UNKNOWN" : ctx.bootSessionId.c_str(),
                  ctx.resetReason.empty() ? "UNKNOWN" : ctx.resetReason.c_str(),
                  ctx.brownoutDetected ? " - BROWNOUT" : "",
                  ctx.wifiConnected ? "Connected" : "Disconnected",
                  ctx.currentSsid.empty() ? "<unset>" : ctx.currentSsid.c_str(),
                  ctx.currentIp.empty() ? "0.0.0.0" : ctx.currentIp.c_str(),
                  static_cast<long>(ctx.currentRssi),
                  static_cast<unsigned long>(ctx.wifiUptimeSec),
                  static_cast<unsigned long>(ctx.wifiDisconnectCount),
                  ctx.loraSummary.c_str(),
                  ctx.meshSecurityReady ? "AES-128-GCM Active" : "Key Unprovisioned",
                  static_cast<unsigned>(activeCount),
                  static_cast<unsigned>(pendingCount),
                  static_cast<unsigned>(deletedCount),
                  static_cast<unsigned long>(ctx.freeHeapBytes));
    out.replyText = buf;
    out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
    return out;
}

RouterOutput TelegramRouter::buildWifiMenu(const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    char buf[384];
    std::snprintf(buf, sizeof(buf),
                  "Wi-Fi Configuration\n"
                  "Current SSID: %s\n"
                  "Password: %s\n"
                  "Status: %s\n"
                  "IP: %s\n\n"
                  "Choose an action or use:\n"
                  "/set_ssid <ssid>\n"
                  "/set_pass <password>\n"
                  "/set_wifi <ssid> | <password>",
                  ctx.currentSsid.empty() ? "<unset>" : ctx.currentSsid.c_str(),
                  ctx.hasStoredPassword ? "<configured>" : "<open/unset>",
                  ctx.wifiConnected ? "Connected" : "Disconnected",
                  ctx.currentIp.empty() ? "0.0.0.0" : ctx.currentIp.c_str());
    out.replyText = buf;

    const std::vector<telegram::MenuButtonItem> items = {
        {"Change SSID", "cmd:wifi_ssid"},
        {"Change Password", "cmd:wifi_pass"},
        {"Change SSID & Pass", "cmd:wifi_both"},
        {"Reconnect Wi-Fi", "cmd:wifi_reconn"}
    };
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:wifi:";
    opts.pageSize = 6;
    opts.columnsPerRow = 2;
    opts.backLabel = "< Back to Menu";
    opts.backCallback = "cmd:menu";
    const auto pg = telegram::TelegramPaginator::buildPage(items, 0, opts);
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildLoraReply(const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    char buf[540];
    std::snprintf(buf, sizeof(buf),
                  "LoRa RA-02 Configuration\n"
                  "Status: %s\n"
                  "Mesh Security: %s\n"
                  "Frequency: 433 MHz (433E6)\n"
                  "SF: SF7 | BW: 125 kHz | CR: 4/5\n"
                  "TX Power: 20 dBm | Sync Word: 0x12\n"
                  "Active Pins (ESP32-S3):\n"
                  "NSS=10 RST=14 DIO0=2 SCK=12 MISO=13 MOSI=11 (3.3V)",
                  ctx.loraSummary.c_str(),
                  ctx.meshSecurityReady ? "AES-128-GCM Active" : "Key Unprovisioned");
    out.replyText = buf;
    out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
    return out;
}

RouterOutput TelegramRouter::buildPendingList(size_t page, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    std::vector<telegram::MenuButtonItem> items;
    for (const auto& p : ctx.poles) {
        if (p.state != PoleRegState::PENDING) continue;
        char lbl[64];
        std::snprintf(lbl, sizeof(lbl), "%s (H%u Q%u%%)",
                      mesh::formatNodeId(p.poleId).c_str(),
                      static_cast<unsigned>(p.hopCount),
                      static_cast<unsigned>(p.linkScore));
        items.push_back({lbl, "pv:" + mesh::formatNodeId(p.poleId)});
    }
    if (items.empty()) {
        out.replyText = "No Pending Poles detected yet.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }

    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:pnd:";
    opts.pageSize = 8;
    opts.columnsPerRow = 1;
    opts.backLabel = "< Back to Menu";
    opts.backCallback = "cmd:menu";
    const auto pg = telegram::TelegramPaginator::buildPage(items, page, opts);

    char header[128];
    std::snprintf(header, sizeof(header),
                  "Pending Poles (%u) — Page %u/%u\nSelect a detected Pole to review & register:",
                  static_cast<unsigned>(items.size()),
                  static_cast<unsigned>(pg.currentPage + 1),
                  static_cast<unsigned>(pg.totalPages));
    out.replyText = header;
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildPendingDetail(uint64_t poleId, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    const PoleRecord* rec = findPole(ctx, poleId);
    if (!rec || rec->state != PoleRegState::PENDING) {
        out.replyText = "Pending Pole no longer available (already registered or deleted).";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }

    const bool isDirect = (rec->hopCount <= 1 && rec->recommendedParentId == mesh::kGatewayNodeId);
    char buf[700];
    std::snprintf(buf, sizeof(buf),
                  "Pending Pole Details\n"
                  "Hardware ID: %s\n"
                  "Reachability: %s (%u hop%s)\n"
                  "Recommended Parent: %s\n"
                  "Backup Parent: %s\n"
                  "Link Score: %u/100 | Path Score: %u/100\n"
                  "RSSI: %d dBm | SNR: %.2f dB\n"
                  "Notice State: queued=%s attempted=%s delivered=%s retries=%lu last_err=%s",
                  mesh::formatNodeId(rec->poleId).c_str(),
                  isDirect ? "Direct" : "Indirect",
                  static_cast<unsigned>(rec->hopCount),
                  rec->hopCount == 1 ? "" : "s",
                  describePoleLabel(ctx, rec->recommendedParentId).c_str(),
                  describePoleLabel(ctx, rec->backupParentId).c_str(),
                  static_cast<unsigned>(rec->linkScore),
                  static_cast<unsigned>(rec->pathScore),
                  static_cast<int>(rec->rssi),
                  static_cast<double>(rec->snrX4) / 4.0,
                  rec->pendingNoticeQueued ? "YES" : "NO",
                  rec->pendingNoticeDeliveryAttempted ? "YES" : "NO",
                  rec->pendingNoticeDelivered ? "YES" : "NO",
                  static_cast<unsigned long>(rec->pendingNoticeRetryCount),
                  rec->pendingNoticeLastFailure.c_str());
    out.replyText = buf;

    const std::vector<telegram::MenuButtonItem> items = {
        {"Register Pole", "pr:" + mesh::formatNodeId(rec->poleId)}
    };
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:pd1:";
    opts.pageSize = 4;
    opts.columnsPerRow = 1;
    opts.backLabel = "< Pending List";
    opts.backCallback = "cmd:pending:0";
    const auto pg = telegram::TelegramPaginator::buildPage(items, 0, opts);
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildActiveList(size_t page, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    std::vector<telegram::MenuButtonItem> items;
    for (const auto& p : ctx.poles) {
        if (p.state != PoleRegState::ACTIVE) continue;
        const std::string lbl = p.name + " [" + relayStateTag(p.confirmedRelayState) + "]";
        items.push_back({lbl, "av:" + mesh::formatNodeId(p.poleId)});
    }
    if (items.empty()) {
        out.replyText = "Active Pole Directory is empty.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }

    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:act:";
    opts.pageSize = 8;
    opts.columnsPerRow = 1;
    opts.backLabel = "< Back to Menu";
    opts.backCallback = "cmd:menu";
    const auto pg = telegram::TelegramPaginator::buildPage(items, page, opts);

    char header[160];
    std::snprintf(header, sizeof(header),
                  "Active Pole Directory (%u) — Page %u/%u\nSelect a Pole to manage ON/OFF & children:",
                  static_cast<unsigned>(items.size()),
                  static_cast<unsigned>(pg.currentPage + 1),
                  static_cast<unsigned>(pg.totalPages));
    out.replyText = header;
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildActiveDetail(uint64_t poleId,
                                               size_t childPage,
                                               const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    const PoleRecord* rec = findPole(ctx, poleId);
    if (!rec || rec->state != PoleRegState::ACTIVE) {
        out.replyText = "Pole is not Active.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }

    const auto descendants = collectDescendants(ctx, rec->poleId);
    std::string descSummary;
    for (size_t i = 0; i < descendants.size() && i < 12; ++i) {
        if (i > 0) descSummary += ", ";
        descSummary += descendants[i].name + " [" + relayStateTag(descendants[i].confirmedRelayState) + "]";
    }
    if (descendants.size() > 12) {
        descSummary += " ...";
    }
    if (descSummary.empty()) {
        descSummary = "<none>";
    }

    const bool isDirect = (rec->parentId == mesh::kGatewayNodeId);
    const char* onlineStr = (rec->onlineState == PoleOnlineState::ONLINE)
        ? "Online"
        : ((rec->onlineState == PoleOnlineState::CONFIRMED_OFFLINE) ? "OFFLINE" : "Unknown (Awaiting Heartbeat)");

    const bool isOffline = (rec->onlineState == PoleOnlineState::CONFIRMED_OFFLINE);
    auto formatPhaseLine = [&](const char* phaseLabel,
                               const PhaseVoltageTelemetry& ph,
                               char* outBuf,
                               size_t outCap) {
        char liveStr[64];
        if (isOffline) {
            std::snprintf(liveStr, sizeof(liveStr), "Unavailable (Pole Offline)");
        } else if (ph.currentValid) {
            std::snprintf(liveStr, sizeof(liveStr), "%.1f V (Live)",
                          static_cast<double>(ph.currentDeciV) / 10.0);
        } else if (ph.currentStatus == static_cast<uint8_t>(mesh::VoltageSensorStatus::DISCONNECTED)) {
            std::snprintf(liveStr, sizeof(liveStr), "Unavailable (Sensor Disconnected)");
        } else if (ph.currentStatus == static_cast<uint8_t>(mesh::VoltageSensorStatus::INVALID_PIN)) {
            std::snprintf(liveStr, sizeof(liveStr), "Unavailable (Invalid ADC Pin)");
        } else {
            std::snprintf(liveStr, sizeof(liveStr), "Unavailable (Uncalibrated / No Sample)");
        }

        char lkvStr[48];
        if (ph.lastKnownValid) {
            std::snprintf(lkvStr, sizeof(lkvStr), "%.1f V (Last Known)",
                          static_cast<double>(ph.lastKnownDeciV) / 10.0);
        } else {
            std::snprintf(lkvStr, sizeof(lkvStr), "None recorded");
        }
        std::snprintf(outBuf, outCap, "%s: %s | Last: %s", phaseLabel, liveStr, lkvStr);
    };

    char phaseRLine[144], phaseYLine[144], phaseBLine[144];
    formatPhaseLine("Phase R (GPIO34)", rec->phaseRTelemetry(), phaseRLine, sizeof(phaseRLine));
    formatPhaseLine("Phase Y (GPIO35)", rec->phaseY, phaseYLine, sizeof(phaseYLine));
    formatPhaseLine("Phase B (GPIO32)", rec->phaseB, phaseBLine, sizeof(phaseBLine));

    char lastHbStr[48];
    if (rec->lastHeartbeatMs == 0) {
        std::snprintf(lastHbStr, sizeof(lastHbStr), "Never");
    } else if (ctx.currentMillis >= rec->lastHeartbeatMs) {
        std::snprintf(lastHbStr, sizeof(lastHbStr), "%lu s ago",
                      static_cast<unsigned long>((ctx.currentMillis - rec->lastHeartbeatMs) / 1000UL));
    } else {
        std::snprintf(lastHbStr, sizeof(lastHbStr), "Recorded");
    }

    char schedStr[64];
    std::snprintf(schedStr, sizeof(schedStr), "%s (%02u:%02u ON -> %02u:%02u OFF)",
                  rec->schedule.enabled ? "Enabled" : "Disabled",
                  static_cast<unsigned>(rec->schedule.onHour),
                  static_cast<unsigned>(rec->schedule.onMinute),
                  static_cast<unsigned>(rec->schedule.offHour),
                  static_cast<unsigned>(rec->schedule.offMinute));

    char routeStr[112];
    if (PoleRegistry::isOperationalForRelay(*rec)) {
        std::snprintf(routeStr, sizeof(routeStr), "ACTIVE (Route Confirmed via ROUTE_ASSIGN_ACK)");
    } else {
        std::snprintf(routeStr,
                      sizeof(routeStr),
                      "ACTIVE (Gateway Saved ONLY - %s; awaiting ROUTE_ASSIGN_ACK)",
                      PoleRegistry::routeAssignStatusToString(rec->routeAssignStatus));
    }

    const char* relayOutStr =
        (rec->confirmedRelayState == 1) ? "ON"
        : ((rec->confirmedRelayState == 0) ? "OFF" : "UNCONFIRMED");
    const std::string relayReasonStr = PoleRegistry::describeRelayStatusReason(*rec);

    char buf[2176];
    std::snprintf(buf, sizeof(buf),
                  "Pole Monitoring & Control: %s\n"
                  "Pole ID: %s\n"
                  "Registration / Route: %s\n"
                  "Connection Status: %s (%s, %u hop%s)\n"
                  "Location: %s\n"
                  "Parent Pole: %s\n"
                  "Relay Output: %s (Last SEQ: %lu)\n"
                  "Relay Reason: %s\n"
                  "Three-Phase Voltage (ZMPT101B):\n"
                  "  %s\n"
                  "  %s\n"
                  "  %s\n"
                  "RSSI: %d dBm | SNR: %.2f dB | Link Quality: %u/100\n"
                  "Last Heartbeat: %s | Last Comm Epoch: %lu\n"
                  "Schedule: %s | Pole Time: %s\n"
                  "Descendants (%u): %s",
                  rec->name.c_str(),
                  mesh::formatNodeId(rec->poleId).c_str(),
                  routeStr,
                  onlineStr,
                  isDirect ? "Direct" : "Indirect",
                  static_cast<unsigned>(rec->hopCount),
                  rec->hopCount == 1 ? "" : "s",
                  rec->location.c_str(),
                  describePoleLabel(ctx, rec->parentId).c_str(),
                  relayOutStr,
                  static_cast<unsigned long>(rec->lastCmdSeq),
                  relayReasonStr.c_str(),
                  phaseRLine,
                  phaseYLine,
                  phaseBLine,
                  static_cast<int>(rec->rssi),
                  static_cast<double>(rec->snrX4) / 4.0,
                  static_cast<unsigned>(rec->linkScore),
                  lastHbStr,
                  static_cast<unsigned long>(rec->lastSuccessfulCommEpochSec),
                  schedStr,
                  rec->poleTimeValid ? "Synced" : "Unsynced",
                  static_cast<unsigned>(descendants.size()),
                  descSummary.c_str());
    out.replyText = buf;

    const std::string idHex = mesh::formatNodeId(rec->poleId);

    // Build action buttons + paginated descendants cleanly under Telegram's 100-button cap
    std::vector<std::vector<telegram::MenuButtonItem>> staticRows;
    staticRows.push_back({
        {rec->name + " ON", "ao:" + idHex},
        {rec->name + " OFF", "af:" + idHex}
    });
    if (!descendants.empty()) {
        staticRows.push_back({
            {"All Under " + rec->name + " ON", "bo:" + idHex},
            {"All Under " + rec->name + " OFF", "bf:" + idHex}
        });
    }
    staticRows.push_back({
        {"Schedule", "sc:" + idHex},
        {"Refresh Monitor", "av:" + idHex}
    });
    staticRows.push_back({
        {"Mesh Ping", "ap:" + idHex},
        {"Delete Pole", "ad:" + idHex}
    });

    std::vector<telegram::MenuButtonItem> childItems;
    for (const auto& d : descendants) {
        const bool isDirectChild = (d.parentId == rec->poleId);
        const std::string lbl =
            std::string(isDirectChild ? "Child: " : "Sub-Child: ") +
            d.name + " [" + relayStateTag(d.confirmedRelayState) + "]";
        childItems.push_back({lbl, "av:" + mesh::formatNodeId(d.poleId)});
    }

    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:chd:" + idHex + ":";
    opts.pageSize = 6; // Keeps total buttons well under Telegram 100-button ceiling
    opts.columnsPerRow = 1;
    opts.backLabel = "< Pole Directory";
    opts.backCallback = "cmd:poles:0";
    const auto pg = telegram::TelegramPaginator::buildPage(childItems, childPage, opts);

    // Combine static action rows + paginated child rows (if any) + back row
    telegram::PaginatedKeyboardResult combined;
    combined.rows = staticRows;
    if (pg.ok) {
        for (const auto& r : pg.rows) {
            combined.rows.push_back(r);
        }
    } else {
        combined.rows.push_back({{"< Pole Directory", "cmd:poles:0"}});
    }
    out.inlineKeyboardJson = combined.toInlineKeyboardJson();
    return out;
}

RouterOutput TelegramRouter::buildScheduleMenu(uint64_t poleId, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    const PoleRecord* rec = findPole(ctx, poleId);
    if (!rec || rec->state != PoleRegState::ACTIVE) {
        out.replyText = "Pole is not Active.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }
    const std::string idHex = mesh::formatNodeId(poleId);
    char buf[420];
    std::snprintf(buf, sizeof(buf),
                  "Individual Pole Schedule: %s (%s)\n"
                  "Status: %s\n"
                  "Scheduled ON: %02u:%02u\n"
                  "Scheduled OFF: %02u:%02u\n"
                  "Schedule SEQ: %lu\n"
                  "Pole Time Sync: %s\n"
                  "Gateway Time: %s",
                  rec->name.c_str(),
                  idHex.c_str(),
                  rec->schedule.enabled ? "Enabled" : "Disabled",
                  static_cast<unsigned>(rec->schedule.onHour),
                  static_cast<unsigned>(rec->schedule.onMinute),
                  static_cast<unsigned>(rec->schedule.offHour),
                  static_cast<unsigned>(rec->schedule.offMinute),
                  static_cast<unsigned long>(rec->schedule.scheduleSeq),
                  rec->poleTimeValid ? "Synced" : "Not Synced",
                  ctx.gatewayTimeValid ? "NTP Valid" : "NTP Pending");
    out.replyText = buf;

    const std::vector<telegram::MenuButtonItem> items = {
        {"Set ON/OFF Time", "scs:" + idHex},
        {"Enable Schedule", "sce:" + idHex},
        {"Disable Schedule", "scd:" + idHex}
    };
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:sch:";
    opts.pageSize = 6;
    opts.columnsPerRow = 1;
    opts.backLabel = "< Back to Pole";
    opts.backCallback = "av:" + idHex;
    const auto pg = telegram::TelegramPaginator::buildPage(items, 0, opts);
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildCommandStatusList(size_t page, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    if (ctx.recentCommands.empty()) {
        out.replyText = "No ON/OFF commands dispatched yet.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }

    std::vector<telegram::MenuButtonItem> items;
    std::string summary = "Recent Command Execution Status:\n";
    const size_t pageSize = 8;
    const size_t totalPages = (ctx.recentCommands.size() + pageSize - 1) / pageSize;
    const size_t curPage = page >= totalPages ? (totalPages - 1) : page;
    const size_t start = curPage * pageSize;
    const size_t end = (start + pageSize < ctx.recentCommands.size())
        ? (start + pageSize)
        : ctx.recentCommands.size();

    for (size_t i = start; i < end; ++i) {
        const auto& c = ctx.recentCommands[i];
        char line[160];
        std::snprintf(line, sizeof(line), "#%lu %s (%s SEQ %lu): %s\n",
                      static_cast<unsigned long>(c.commandId),
                      c.targetName.empty() ? mesh::formatNodeId(c.targetPoleId).c_str() : c.targetName.c_str(),
                      c.action ? "ON" : "OFF",
                      static_cast<unsigned long>(c.seq),
                      CommandManager::statusToString(c.status));
        summary += line;
    }

    for (const auto& c : ctx.recentCommands) {
        std::string lbl = "#" + std::to_string(c.commandId) + " " +
                          (c.targetName.empty() ? mesh::formatNodeId(c.targetPoleId) : c.targetName);
        items.push_back({lbl, "av:" + mesh::formatNodeId(c.targetPoleId)});
    }

    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:cmd:";
    opts.pageSize = pageSize;
    opts.columnsPerRow = 2;
    opts.backLabel = "< Back to Menu";
    opts.backCallback = "cmd:menu";
    const auto pg = telegram::TelegramPaginator::buildPage(items, curPage, opts);
    out.replyText = summary;
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildDeleteConfirm(uint64_t poleId, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    const PoleRecord* rec = findPole(ctx, poleId);
    if (!rec || rec->state != PoleRegState::ACTIVE) {
        out.replyText = "Pole is not Active.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }
    const auto descendants = collectDescendants(ctx, poleId);
    if (!descendants.empty()) {
        out.replyText = "Cannot delete Pole '" + rec->name + "' (" + mesh::formatNodeId(poleId) +
                        "): " + std::to_string(descendants.size()) +
                        " active downstream child/descendant Pole(s) depend on it.\n"
                        "Re-parent or delete downstream Poles first.";
        const std::vector<telegram::MenuButtonItem> items = {
            {"< Back to Pole", "av:" + mesh::formatNodeId(poleId)}
        };
        telegram::PaginationOptions opts;
        opts.pageCallbackPrefix = "pg:dc1:";
        opts.pageSize = 2;
        opts.columnsPerRow = 1;
        const auto pg = telegram::TelegramPaginator::buildPage(items, 0, opts);
        out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
        return out;
    }
    out.replyText = "Confirm deleting Pole '" + rec->name + "' (" + mesh::formatNodeId(poleId) +
                    ")?\nIt will be removed from Active Directory and will NOT auto-reactivate if seen again.";
    const std::vector<telegram::MenuButtonItem> items = {
        {"Confirm Delete", "adc:" + mesh::formatNodeId(poleId)},
        {"Cancel", "av:" + mesh::formatNodeId(poleId)}
    };
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:dc1:";
    opts.pageSize = 4;
    opts.columnsPerRow = 2;
    const auto pg = telegram::TelegramPaginator::buildPage(items, 0, opts);
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildDeletedList(size_t page, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    std::vector<telegram::MenuButtonItem> items;
    for (const auto& p : ctx.poles) {
        if (p.state != PoleRegState::DELETED) continue;
        const std::string baseName = p.name.empty() ? std::string("Unnamed") : p.name;
        const std::string lbl = baseName + " [" + mesh::formatNodeId(p.poleId) + "]" +
                                (p.redetectedAfterDelete ? " *" : "");
        items.push_back({lbl, "dv:" + mesh::formatNodeId(p.poleId)});
    }
    if (items.empty()) {
        out.replyText = "No Deleted Poles in history.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }

    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:del:";
    opts.pageSize = 8;
    opts.columnsPerRow = 1;
    opts.backLabel = "< Back to Menu";
    opts.backCallback = "cmd:menu";
    const auto pg = telegram::TelegramPaginator::buildPage(items, page, opts);

    char header[160];
    std::snprintf(header, sizeof(header),
                  "Deleted Poles (%u) — Page %u/%u\n(* = physically re-detected; requires explicit restore)",
                  static_cast<unsigned>(items.size()),
                  static_cast<unsigned>(pg.currentPage + 1),
                  static_cast<unsigned>(pg.totalPages));
    out.replyText = header;
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildDeletedDetail(uint64_t poleId, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    const PoleRecord* rec = findPole(ctx, poleId);
    if (!rec || rec->state != PoleRegState::DELETED) {
        out.replyText = "Deleted Pole record not found.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }

    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "Deleted Pole Record\n"
                  "Hardware ID: %s\n"
                  "Saved Name: %s\n"
                  "Saved Location: %s\n"
                  "Saved Parent: %s\n"
                  "Re-detected: %s\n"
                  "Last Link Score: %u/100 (RSSI %d dBm)",
                  mesh::formatNodeId(rec->poleId).c_str(),
                  rec->name.c_str(),
                  rec->location.c_str(),
                  describePoleLabel(ctx, rec->parentId).c_str(),
                  rec->redetectedAfterDelete ? "YES (awaiting admin action)" : "No",
                  static_cast<unsigned>(rec->linkScore),
                  static_cast<int>(rec->rssi));
    out.replyText = buf;

    const std::vector<telegram::MenuButtonItem> items = {
        {"Restore Previous", "dr:" + mesh::formatNodeId(rec->poleId)},
        {"Re-register (Edit)", "drr:" + mesh::formatNodeId(rec->poleId)}
    };
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:dd1:";
    opts.pageSize = 4;
    opts.columnsPerRow = 1;
    opts.backLabel = "< Deleted List";
    opts.backCallback = "cmd:deleted:0";
    const auto pg = telegram::TelegramPaginator::buildPage(items, 0, opts);
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildMeshTopology(size_t page, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    std::vector<telegram::MenuButtonItem> items;
    std::string summary = "Mesh Topology\n";
    for (const auto& p : ctx.poles) {
        if (p.state != PoleRegState::ACTIVE) continue;
        char line[140];
        std::snprintf(line, sizeof(line), "- %s (H%u, Q%u%%, %s) <- %s\n",
                      p.name.c_str(),
                      static_cast<unsigned>(p.hopCount),
                      static_cast<unsigned>(p.linkScore),
                      relayStateTag(p.confirmedRelayState),
                      describePoleLabel(ctx, p.parentId).c_str());
        summary += line;
        items.push_back({p.name + " (" + mesh::formatNodeId(p.poleId) + ")",
                         "av:" + mesh::formatNodeId(p.poleId)});
    }
    if (items.empty()) {
        out.replyText = "Mesh Topology: Gateway only (0 Active Poles registered).";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }

    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:msh:";
    opts.pageSize = 8;
    opts.columnsPerRow = 1;
    opts.backLabel = "< Back to Menu";
    opts.backCallback = "cmd:menu";
    const auto pg = telegram::TelegramPaginator::buildPage(items, page, opts);
    out.replyText = summary;
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildParentSelector(size_t page, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    const PoleRecord* target = findPole(ctx, stagedPoleId_);
    const uint64_t recParent = target ? target->recommendedParentId : mesh::kGatewayNodeId;

    std::vector<telegram::MenuButtonItem> items;
    std::string gwLbl = (recParent == mesh::kGatewayNodeId)
        ? "GATEWAY (Direct) [Recommended]"
        : "GATEWAY (Direct)";
    items.push_back({gwLbl, "pp:GATEWAY"});

    for (const auto& p : ctx.poles) {
        if (p.state != PoleRegState::ACTIVE || p.poleId == stagedPoleId_) {
            continue;
        }
        std::string lbl = p.name + " [" + mesh::formatNodeId(p.poleId) + "]";
        if (p.poleId == recParent) {
            lbl += " [Recommended]";
        }
        items.push_back({lbl, "pp:" + mesh::formatNodeId(p.poleId)});
    }

    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:par:";
    opts.pageSize = 8;
    opts.columnsPerRow = 1;
    opts.backLabel = "Cancel";
    opts.backCallback = "cmd:menu";
    const auto pg = telegram::TelegramPaginator::buildPage(items, page, opts);

    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "Step 3/4: Select Parent for '%s' (%s)\nRecommended by LoRa link quality: %s",
                  stagedPoleName_.c_str(),
                  mesh::formatNodeId(stagedPoleId_).c_str(),
                  describePoleLabel(ctx, recParent).c_str());
    out.replyText = buf;
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildRegistrationConfirm(const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    char buf[512];
    const char* title = stagedIsReregister_
        ? "Step 4/4: Confirm Deleted Pole Re-registration"
        : "Step 4/4: Confirm New Pole Registration";
    const char* prompt = stagedIsReregister_
        ? "Save re-registration in Gateway Registry and send ROUTE_ASSIGN? (Operational after destination ROUTE_ASSIGN_ACK.)"
        : "Save in Gateway Registry and send ROUTE_ASSIGN to Pole?";
    const char* btnLabel = stagedIsReregister_ ? "Approve Re-registration" : "Approve & Activate";
    std::snprintf(buf, sizeof(buf),
                  "%s\n"
                  "Hardware ID: %s\n"
                  "Pole Name: %s\n"
                  "Location: %s\n"
                  "Parent: %s\n\n"
                  "%s",
                  title,
                  mesh::formatNodeId(stagedPoleId_).c_str(),
                  stagedPoleName_.c_str(),
                  stagedPoleLoc_.c_str(),
                  describePoleLabel(ctx, stagedParentId_).c_str(),
                  prompt);
    out.replyText = buf;

    const std::vector<telegram::MenuButtonItem> items = {
        {btnLabel, "pc:" + mesh::formatNodeId(stagedPoleId_)},
        {"Cancel", "cmd:menu"}
    };
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:cfm:";
    opts.pageSize = 4;
    opts.columnsPerRow = 2;
    const auto pg = telegram::TelegramPaginator::buildPage(items, 0, opts);
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::buildOtaMenu(const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    char stagedStr[128];
    if (ctx.stagedPoleOtaReady) {
        std::snprintf(stagedStr, sizeof(stagedStr), "Ready (%lu B, %u chunks, SHA %s...)",
                      static_cast<unsigned long>(ctx.stagedPoleOtaBytes),
                      static_cast<unsigned>(ctx.stagedPoleOtaChunks),
                      ctx.stagedPoleOtaShaPrefix.c_str());
    } else {
        std::snprintf(stagedStr, sizeof(stagedStr), "None staged");
    }

    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "OTA Firmware Management\n"
                  "Gateway Target: ESP32-S3 (%s)\n"
                  "Staged Pole ESP32 Binary: %s\n"
                  "Pole OTA Campaign: %s\n"
                  "Configured GW URL: %s\n"
                  "Configured Pole URL: %s",
                  ctx.firmwareVersion.c_str(),
                  stagedStr,
                  ctx.poleOtaRunning ? "IN PROGRESS" : "Idle",
                  ctx.configuredGwOtaUrl.empty() ? "<unset>" : ctx.configuredGwOtaUrl.c_str(),
                  ctx.configuredPoleOtaUrl.empty() ? "<unset>" : ctx.configuredPoleOtaUrl.c_str());
    out.replyText = buf;

    const std::vector<telegram::MenuButtonItem> items = {
        {"Gateway OTA (ESP32-S3)", "ota:gw"},
        {"Stage Pole Firmware", "ota:stage"},
        {"Individual Pole OTA", "ota:ind:0"},
        {"All Poles OTA", "ota:all"},
        {"OTA Status", "ota:st:0"}
    };
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:ota:";
    opts.pageSize = 8;
    opts.columnsPerRow = 1;
    opts.backLabel = "< Back to Menu";
    opts.backCallback = "cmd:menu";
    const auto pg = telegram::TelegramPaginator::buildPage(items, 0, opts);
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}

RouterOutput TelegramRouter::buildOtaIndividualList(size_t page, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    std::vector<telegram::MenuButtonItem> items;
    for (const auto& p : ctx.poles) {
        if (p.state != PoleRegState::ACTIVE) continue;
        const std::string lbl = p.name + " (" +
                                (p.parentId == mesh::kGatewayNodeId ? "Direct" : "Indirect") + ")";
        items.push_back({lbl, "otap:" + mesh::formatNodeId(p.poleId)});
    }
    if (items.empty()) {
        out.replyText = "No Active Registered Poles available for OTA.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:oi:";
    opts.pageSize = 8;
    opts.columnsPerRow = 1;
    opts.backLabel = "< OTA Menu";
    opts.backCallback = "cmd:ota";
    const auto pg = telegram::TelegramPaginator::buildPage(items, page, opts);
    char header[160];
    std::snprintf(header, sizeof(header),
                  "Select Individual Pole for OTA (%u Active) — Page %u/%u:",
                  static_cast<unsigned>(items.size()),
                  static_cast<unsigned>(pg.currentPage + 1),
                  static_cast<unsigned>(pg.totalPages));
    out.replyText = header;
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}

RouterOutput TelegramRouter::buildOtaAllConfirm(const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    size_t directCount = 0, indirectCount = 0;
    for (const auto& p : ctx.poles) {
        if (p.state != PoleRegState::ACTIVE) continue;
        if (p.parentId == mesh::kGatewayNodeId) ++directCount;
        else ++indirectCount;
    }
    if (directCount + indirectCount == 0) {
        out.replyText = "No Active Registered Poles found in registry.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }
    char buf[320];
    std::snprintf(buf, sizeof(buf),
                  "Confirm All Registered Poles OTA?\n"
                  "Active Targets: %u total (%u Direct, %u Indirect)\n"
                  "Each Pole will receive chunked firmware over LoRa, verify SHA-256, reboot, and confirm separately.",
                  static_cast<unsigned>(directCount + indirectCount),
                  static_cast<unsigned>(directCount),
                  static_cast<unsigned>(indirectCount));
    out.replyText = buf;
    const std::vector<telegram::MenuButtonItem> items = {
        {"Start All Pole OTA", "ota:all_cfm"},
        {"Cancel", "cmd:ota"}
    };
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:ocf:";
    opts.pageSize = 4;
    opts.columnsPerRow = 2;
    const auto pg = telegram::TelegramPaginator::buildPage(items, 0, opts);
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}

RouterOutput TelegramRouter::buildOtaStatusList(size_t page, const RouterInputContext& ctx) const {
    RouterOutput out;
    out.shouldReply = true;
    if (ctx.otaJobs.empty()) {
        out.replyText = "No Pole OTA campaign run yet.";
        const std::vector<telegram::MenuButtonItem> back = {{"< OTA Menu", "cmd:ota"}};
        telegram::PaginationOptions opts;
        opts.pageCallbackPrefix = "pg:os0:";
        const auto pg = telegram::TelegramPaginator::buildPage(back, 0, opts);
        out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
        return out;
    }

    const size_t pageSize = 8;
    const size_t totalPages = (ctx.otaJobs.size() + pageSize - 1) / pageSize;
    const size_t curPage = page >= totalPages ? (totalPages - 1) : page;
    const size_t start = curPage * pageSize;
    const size_t end = (start + pageSize < ctx.otaJobs.size()) ? (start + pageSize) : ctx.otaJobs.size();

    std::string summary = "Pole OTA Status (Page " + std::to_string(curPage + 1) + "/" +
                          std::to_string(totalPages) + "):\n";
    std::vector<telegram::MenuButtonItem> items;
    for (size_t i = start; i < end; ++i) {
        const auto& j = ctx.otaJobs[i];
        char line[160];
        std::snprintf(line, sizeof(line), "- %s (%s): %s [%u/%u chunks] %s\n",
                      j.poleName.c_str(),
                      j.isIndirect ? "Indirect" : "Direct",
                      ota::OtaCampaignManager::jobStateToString(j.state),
                      static_cast<unsigned>(j.confirmedChunks),
                      static_cast<unsigned>(j.totalChunks),
                      j.detail.c_str());
        summary += line;
    }
    for (const auto& j : ctx.otaJobs) {
        items.push_back({j.poleName + ": " + ota::OtaCampaignManager::jobStateToString(j.state),
                         "av:" + mesh::formatNodeId(j.poleId)});
    }
    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:os:";
    opts.pageSize = pageSize;
    opts.columnsPerRow = 1;
    opts.backLabel = "< OTA Menu";
    opts.backCallback = "cmd:ota";
    const auto pg = telegram::TelegramPaginator::buildPage(items, curPage, opts);
    out.replyText = summary;
    out.inlineKeyboardJson = pg.ok ? pg.toInlineKeyboardJson() : "[]";
    return out;
}


RouterOutput TelegramRouter::handleDirectWifiCommand(const std::string& text,
                                                     const RouterInputContext& ctx) {
    RouterOutput out;
    out.shouldReply = true;

    if (text.rfind("/set_ssid ", 0) == 0) {
        const std::string newSsid = text.substr(10);
        const auto v = validateWifiSsid(newSsid);
        if (!v.ok) {
            out.replyText = std::string("Invalid SSID: ") + v.error;
            return out;
        }
        out.action = RouterActionType::UPDATE_WIFI;
        out.newWifiSsid = newSsid;
        out.keepExistingPassword = true;
        out.replyText = "Saving new SSID '" + newSsid + "' and reconnecting...";
        return out;
    }

    if (text.rfind("/set_pass ", 0) == 0) {
        if (ctx.currentSsid.empty()) {
            out.replyText = "Cannot set password before an SSID is configured. Use /set_wifi <ssid> | <password>.";
            return out;
        }
        const std::string rawPass = text.substr(10);
        const std::string newPass = (rawPass == "-") ? "" : rawPass;
        const auto v = validateWifiPassword(newPass);
        if (!v.ok) {
            out.replyText = std::string("Invalid Wi-Fi password: ") + v.error;
            return out;
        }
        out.action = RouterActionType::UPDATE_WIFI;
        out.newWifiSsid = ctx.currentSsid;
        out.newWifiPassword = newPass;
        out.keepExistingPassword = false;
        out.replyText = "Saving updated Wi-Fi password for '" + ctx.currentSsid + "' and reconnecting...";
        return out;
    }

    if (text.rfind("/set_wifi ", 0) == 0) {
        const std::string payload = text.substr(10);
        const size_t sep = payload.find('|');
        if (sep == std::string::npos) {
            out.replyText = "Usage: /set_wifi <ssid> | <password>";
            return out;
        }
        std::string newSsid = payload.substr(0, sep);
        std::string newPass = payload.substr(sep + 1);
        while (!newSsid.empty() && newSsid.back() == ' ') newSsid.pop_back();
        while (!newPass.empty() && newPass.front() == ' ') newPass.erase(newPass.begin());
        if (newPass == "-") newPass.clear();

        const auto vSsid = validateWifiSsid(newSsid);
        if (!vSsid.ok) {
            out.replyText = std::string("Invalid SSID: ") + vSsid.error;
            return out;
        }
        const auto vPass = validateWifiPassword(newPass);
        if (!vPass.ok) {
            out.replyText = std::string("Invalid Wi-Fi password: ") + vPass.error;
            return out;
        }
        out.action = RouterActionType::UPDATE_WIFI;
        out.newWifiSsid = newSsid;
        out.newWifiPassword = newPass;
        out.keepExistingPassword = false;
        out.replyText = "Saving Wi-Fi credentials for '" + newSsid + "' and reconnecting...";
        return out;
    }

    out.shouldReply = false;
    return out;
}

RouterOutput TelegramRouter::handlePendingInput(const std::string& text,
                                                const RouterInputContext& ctx) {
    RouterOutput out;
    out.shouldReply = true;

    if (text == "/cancel") {
        resetInputState();
        out.replyText = "Operation cancelled.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }

    if (inputState_ == AdminInputState::AWAITING_SSID) {
        const auto v = validateWifiSsid(text);
        if (!v.ok) {
            out.replyText = std::string("Invalid SSID: ") + v.error + " Try again or send /cancel.";
            return out;
        }
        resetInputState();
        out.action = RouterActionType::UPDATE_WIFI;
        out.newWifiSsid = text;
        out.keepExistingPassword = true;
        out.replyText = "Saving new SSID '" + text + "' and reconnecting...";
        return out;
    }

    if (inputState_ == AdminInputState::AWAITING_PASS) {
        if (ctx.currentSsid.empty()) {
            resetInputState();
            out.replyText = "No SSID is currently configured. Use 'Change SSID & Pass' first.";
            return out;
        }
        const std::string newPass = (text == "-") ? "" : text;
        const auto v = validateWifiPassword(newPass);
        if (!v.ok) {
            out.replyText = std::string("Invalid password: ") + v.error + " Try again or send /cancel.";
            return out;
        }
        resetInputState();
        out.action = RouterActionType::UPDATE_WIFI;
        out.newWifiSsid = ctx.currentSsid;
        out.newWifiPassword = newPass;
        out.keepExistingPassword = false;
        out.replyText = "Saving updated Wi-Fi password for '" + ctx.currentSsid + "' and reconnecting...";
        return out;
    }

    if (inputState_ == AdminInputState::AWAITING_BOTH_SSID) {
        const auto v = validateWifiSsid(text);
        if (!v.ok) {
            out.replyText = std::string("Invalid SSID: ") + v.error + " Try again or send /cancel.";
            return out;
        }
        stagedSsid_ = text;
        inputState_ = AdminInputState::AWAITING_BOTH_PASS;
        out.replyText = "Step 2/2: Send the Wi-Fi password for '" + stagedSsid_ +
                        "' (8-63 chars, or '-' for open network), or /cancel.\n"
                        "For security, delete your password message after sending.";
        return out;
    }

    if (inputState_ == AdminInputState::AWAITING_BOTH_PASS) {
        const std::string newPass = (text == "-") ? "" : text;
        const auto v = validateWifiPassword(newPass);
        if (!v.ok) {
            out.replyText = std::string("Invalid password: ") + v.error + " Try again or send /cancel.";
            return out;
        }
        const std::string targetSsid = stagedSsid_;
        resetInputState();
        out.action = RouterActionType::UPDATE_WIFI;
        out.newWifiSsid = targetSsid;
        out.newWifiPassword = newPass;
        out.keepExistingPassword = false;
        out.replyText = "Saving Wi-Fi credentials for '" + targetSsid + "' and reconnecting...";
        return out;
    }

    if (inputState_ == AdminInputState::AWAITING_POLE_NAME) {
        const size_t nameChars = telegram::TelegramPaginator::utf8CharCount(text);
        if (!telegram::TelegramPaginator::isValidUtf8(text) ||
            text.empty() ||
            nameChars > PoleRegistry::kMaxPoleNameLen ||
            text.size() > PoleRegistry::kMaxPoleNameBytes) {
            out.replyText = "Pole Name must be 1-32 characters. Try again or /cancel:";
            return out;
        }
        stagedPoleName_ = text;
        inputState_ = AdminInputState::AWAITING_POLE_LOCATION;
        out.replyText = "Step 2/4: Send Pole Location (1-48 characters), or /cancel:";
        return out;
    }

    if (inputState_ == AdminInputState::AWAITING_POLE_LOCATION) {
        const size_t locChars = telegram::TelegramPaginator::utf8CharCount(text);
        if (!telegram::TelegramPaginator::isValidUtf8(text) ||
            text.empty() ||
            locChars > PoleRegistry::kMaxPoleLocationLen ||
            text.size() > PoleRegistry::kMaxPoleLocationBytes) {
            out.replyText = "Pole Location must be 1-48 characters. Try again or /cancel:";
            return out;
        }
        stagedPoleLoc_ = text;
        inputState_ = AdminInputState::AWAITING_POLE_PARENT;
        return buildParentSelector(0, ctx);
    }

    if (inputState_ == AdminInputState::AWAITING_POLE_SCHEDULE) {
        PoleSchedule parsed;
        std::string err;
        if (!parseScheduleText(text, parsed, err)) {
            out.replyText = "Invalid schedule: " + err + " Try again or /cancel:";
            return out;
        }
        const uint64_t targetId = stagedPoleId_;
        resetInputState();
        out.action = RouterActionType::SET_POLE_SCHEDULE;
        out.targetPoleId = targetId;
        out.schedule = parsed;
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "Saving & dispatching schedule (%02u:%02u ON -> %02u:%02u OFF) to %s...",
                      static_cast<unsigned>(parsed.onHour),
                      static_cast<unsigned>(parsed.onMinute),
                      static_cast<unsigned>(parsed.offHour),
                      static_cast<unsigned>(parsed.offMinute),
                      describePoleLabel(ctx, targetId).c_str());
        out.replyText = buf;
        return out;
    }

    if (inputState_ == AdminInputState::AWAITING_GW_OTA_SOURCE ||
        inputState_ == AdminInputState::AWAITING_POLE_OTA_SOURCE) {
        const bool isGw = (inputState_ == AdminInputState::AWAITING_GW_OTA_SOURCE);
        std::string trimmed = text;
        while (!trimmed.empty() && trimmed.front() == ' ') trimmed.erase(trimmed.begin());
        while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();

        std::string url = trimmed;
        std::string shaHex;
        const size_t sp = trimmed.find(' ');
        if (sp != std::string::npos) {
            url    = trimmed.substr(0, sp);
            shaHex = trimmed.substr(sp + 1);
            while (!shaHex.empty() && shaHex.front() == ' ') shaHex.erase(shaHex.begin());
        }
        if (url == "/default") {
            url = isGw ? ctx.configuredGwOtaUrl : ctx.configuredPoleOtaUrl;
        }
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
            out.replyText = "Send a valid http(s):// .bin URL (optional `<url> <sha256_64hex>`), upload a .bin file, or /cancel:";
            return out;
        }
        if (!shaHex.empty()) {
            uint8_t dummy[ota::kSha256Bytes];
            if (!ota::parseSha256Hex(shaHex, dummy)) {
                out.replyText = "Invalid 64-hex SHA-256 digest. Try again or /cancel:";
                return out;
            }
        }
        resetInputState();
        out.action = isGw ? RouterActionType::START_GW_OTA_URL : RouterActionType::STAGE_POLE_OTA_URL;
        out.otaUrl = url;
        out.otaExpectedSha256 = shaHex;
        out.replyText = isGw
            ? "Downloading and verifying ESP32-S3 Gateway firmware..."
            : "Downloading and staging ESP32 Pole firmware to Gateway flash...";
        return out;
    }

    out.shouldReply = false;
    return out;
}

RouterOutput TelegramRouter::handleIncoming(const std::string& chatId,
                                            const std::string& text,
                                            bool isCallbackQuery,
                                            const RouterInputContext& ctx) {
    RouterOutput out;
    if (!isAuthorized(chatId, ctx.authorizedAdminChatId)) {
        out.shouldReply = true;
        out.replyText = "Unauthorized access. This Gateway accepts commands only from the configured administrator.";
        return out;
    }

    if (isCallbackQuery) {
        if (text == "pg:noop") {
            out.ackCallbackOnly = true;
            return out;
        }
        if (text == "cmd:menu") {
            resetInputState();
            return buildMainMenu(ctx);
        }
        if (text == "cmd:status") {
            resetInputState();
            return buildStatusReply(ctx);
        }
        if (text == "cmd:wifi") {
            resetInputState();
            return buildWifiMenu(ctx);
        }
        if (text == "cmd:lora") {
            resetInputState();
            return buildLoraReply(ctx);
        }
        if (text == "cmd:wifi_ssid") {
            resetInputState();
            inputState_ = AdminInputState::AWAITING_SSID;
            out.shouldReply = true;
            out.replyText = "Send the new Wi-Fi SSID (1-32 characters), or /cancel:";
            return out;
        }
        if (text == "cmd:wifi_pass") {
            resetInputState();
            inputState_ = AdminInputState::AWAITING_PASS;
            out.shouldReply = true;
            out.replyText = "Send the new Wi-Fi password (8-63 characters, or '-' for open network), or /cancel.\n"
                            "For security, delete your message after sending.";
            return out;
        }
        if (text == "cmd:wifi_both") {
            resetInputState();
            inputState_ = AdminInputState::AWAITING_BOTH_SSID;
            out.shouldReply = true;
            out.replyText = "Step 1/2: Send the new Wi-Fi SSID (1-32 characters), or /cancel:";
            return out;
        }
        if (text == "cmd:wifi_reconn") {
            resetInputState();
            out.shouldReply = true;
            out.action = RouterActionType::RECONNECT_WIFI;
            out.replyText = "Reconnecting Wi-Fi with stored configuration...";
            return out;
        }
        if (text == "cmd:all_on") {
            resetInputState();
            out.shouldReply = false;
            out.action = RouterActionType::ALL_ON;
            return out;
        }
        if (text == "cmd:all_off") {
            resetInputState();
            out.shouldReply = false;
            out.action = RouterActionType::ALL_OFF;
            return out;
        }

        size_t page = 0;
        if (text == "cmd:pending:0" || parsePageSuffix(text, "pg:pnd:", page)) {
            resetInputState();
            return buildPendingList(page, ctx);
        }
        if (text == "cmd:poles:0" || parsePageSuffix(text, "pg:act:", page)) {
            resetInputState();
            return buildActiveList(page, ctx);
        }
        if (text == "cmd:cmds:0" || parsePageSuffix(text, "pg:cmd:", page)) {
            resetInputState();
            return buildCommandStatusList(page, ctx);
        }
        if (text == "cmd:deleted:0" || parsePageSuffix(text, "pg:del:", page)) {
            resetInputState();
            return buildDeletedList(page, ctx);
        }
        if (text == "cmd:mesh:0" || parsePageSuffix(text, "pg:msh:", page)) {
            resetInputState();
            return buildMeshTopology(page, ctx);
        }
        if (text == "cmd:ota") {
            resetInputState();
            return buildOtaMenu(ctx);
        }
        if (text == "ota:gw") {
            resetInputState();
            inputState_ = AdminInputState::AWAITING_GW_OTA_SOURCE;
            out.shouldReply = true;
            out.replyText = std::string("Gateway OTA (ESP32-S3):\n"
                            "Upload the ESP32-S3 .bin file directly in this chat, OR send an http(s):// URL "
                            "(optionally <url> <64hex_sha256>") +
                            (ctx.configuredGwOtaUrl.empty() ? "" : ", or /default to use configured URL") +
                            "), or /cancel:";
            return out;
        }
        if (text == "ota:stage") {
            resetInputState();
            inputState_ = AdminInputState::AWAITING_POLE_OTA_SOURCE;
            out.shouldReply = true;
            out.replyText = std::string("Stage Pole Firmware (ESP32 DevKit):\n"
                            "Upload the Pole .bin file directly in this chat, OR send an http(s):// URL "
                            "(optionally <url> <64hex_sha256>") +
                            (ctx.configuredPoleOtaUrl.empty() ? "" : ", or /default to use configured URL") +
                            "), or /cancel:";
            return out;
        }
        if (text == "ota:ind:0" || parsePageSuffix(text, "pg:oi:", page)) {
            resetInputState();
            return buildOtaIndividualList(page, ctx);
        }
        if (text == "ota:all") {
            resetInputState();
            return buildOtaAllConfirm(ctx);
        }
        if (text == "ota:all_cfm") {
            resetInputState();
            out.shouldReply = true;
            out.action = RouterActionType::START_POLE_OTA_ALL;
            out.replyText = "Initiating All Registered Poles OTA campaign (Direct + Indirect)...";
            return out;
        }
        if (text == "ota:st:0" || parsePageSuffix(text, "pg:os:", page)) {
            resetInputState();
            return buildOtaStatusList(page, ctx);
        }
        uint64_t poleId = 0;
        if (text.rfind("otap:", 0) == 0 && mesh::parseNodeId(text.substr(5), poleId)) {
            resetInputState();
            out.shouldReply = true;
            out.action = RouterActionType::START_POLE_OTA_ONE;
            out.targetPoleId = poleId;
            out.replyText = "Initiating Individual Pole OTA for " + describePoleLabel(ctx, poleId) + "...";
            return out;
        }
        if (inputState_ == AdminInputState::AWAITING_POLE_PARENT &&
            parsePageSuffix(text, "pg:par:", page)) {
            return buildParentSelector(page, ctx);
        }

        if (parseChildPageCallback(text, poleId, page)) {
            resetInputState();
            return buildActiveDetail(poleId, page, ctx);
        }

        if (text.rfind("pv:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            return buildPendingDetail(poleId, ctx);
        }
        if (text.rfind("pr:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            const PoleRecord* rec = findPole(ctx, poleId);
            if (!rec || rec->state != PoleRegState::PENDING) {
                out.shouldReply = true;
                out.replyText = "Pole is no longer Pending (duplicate registration blocked).";
                out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
                return out;
            }
            resetInputState();
            stagedPoleId_ = poleId;
            stagedIsReregister_ = false;
            inputState_ = AdminInputState::AWAITING_POLE_NAME;
            out.shouldReply = true;
            out.replyText = "Step 1/4: Registering Pole " + mesh::formatNodeId(poleId) +
                            "\nSend Pole Name (1-32 characters), or /cancel:";
            return out;
        }
        if (text.rfind("pp:", 0) == 0 && inputState_ == AdminInputState::AWAITING_POLE_PARENT) {
            uint64_t chosenParent = 0;
            if (!mesh::parseNodeId(text.substr(3), chosenParent)) {
                out.shouldReply = true;
                out.replyText = "Invalid parent selection.";
                return out;
            }
            stagedParentId_ = chosenParent;
            inputState_ = AdminInputState::AWAITING_POLE_CONFIRM;
            return buildRegistrationConfirm(ctx);
        }
        if (text.rfind("pc:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            if (inputState_ != AdminInputState::AWAITING_POLE_CONFIRM || poleId != stagedPoleId_) {
                resetInputState();
                out.shouldReply = true;
                out.replyText = "Registration session expired. Please re-open the Pole menu.";
                out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
                return out;
            }
            out.shouldReply = true;
            out.action = stagedIsReregister_
                ? RouterActionType::REREGISTER_POLE
                : RouterActionType::REGISTER_POLE;
            out.targetPoleId     = stagedPoleId_;
            out.selectedParentId = stagedParentId_;
            out.poleName         = stagedPoleName_;
            out.poleLocation     = stagedPoleLoc_;
            out.replyText = std::string(stagedIsReregister_
                                ? "Saving Deleted Pole re-registration for '"
                                : "Saving new Pole registration for '") +
                            stagedPoleName_ + "' (" +
                            mesh::formatNodeId(stagedPoleId_) + ") in Gateway Registry...";
            resetInputState();
            return out;
        }
        if (text.rfind("av:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            return buildActiveDetail(poleId, 0, ctx);
        }
        if (text.rfind("sc:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            return buildScheduleMenu(poleId, ctx);
        }
        if (text.rfind("scs:", 0) == 0 && mesh::parseNodeId(text.substr(4), poleId)) {
            const PoleRecord* rec = findPole(ctx, poleId);
            if (!rec || rec->state != PoleRegState::ACTIVE) {
                out.shouldReply = true;
                out.replyText = "Pole is not Active.";
                out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
                return out;
            }
            resetInputState();
            stagedPoleId_ = poleId;
            inputState_ = AdminInputState::AWAITING_POLE_SCHEDULE;
            out.shouldReply = true;
            out.replyText = "Send schedule for '" + rec->name +
                            "' in 24-hour format: ON_HH:MM OFF_HH:MM (e.g. 18:30 06:00), or /cancel:";
            return out;
        }
        if (text.rfind("sce:", 0) == 0 && mesh::parseNodeId(text.substr(4), poleId)) {
            resetInputState();
            out.shouldReply = true;
            out.action = RouterActionType::ENABLE_POLE_SCHEDULE;
            out.targetPoleId = poleId;
            out.replyText = "Enabling individual schedule for " + describePoleLabel(ctx, poleId) + "...";
            return out;
        }
        if (text.rfind("scd:", 0) == 0 && mesh::parseNodeId(text.substr(4), poleId)) {
            resetInputState();
            out.shouldReply = true;
            out.action = RouterActionType::DISABLE_POLE_SCHEDULE;
            out.targetPoleId = poleId;
            out.replyText = "Disabling individual schedule for " + describePoleLabel(ctx, poleId) + "...";
            return out;
        }
        if (text.rfind("ao:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            out.shouldReply = false;
            out.action = RouterActionType::POLE_ON;
            out.targetPoleId = poleId;
            return out;
        }
        if (text.rfind("af:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            out.shouldReply = false;
            out.action = RouterActionType::POLE_OFF;
            out.targetPoleId = poleId;
            return out;
        }
        if (text.rfind("bo:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            out.shouldReply = false;
            out.action = RouterActionType::BRANCH_ON;
            out.targetPoleId = poleId;
            return out;
        }
        if (text.rfind("bf:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            out.shouldReply = false;
            out.action = RouterActionType::BRANCH_OFF;
            out.targetPoleId = poleId;
            return out;
        }
        if (text.rfind("ap:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            out.shouldReply = true;
            out.action = RouterActionType::MESH_PING_POLE;
            out.targetPoleId = poleId;
            out.replyText = "Sending multi-hop Mesh Ping to " + describePoleLabel(ctx, poleId) + "...";
            return out;
        }
        if (text.rfind("ad:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            return buildDeleteConfirm(poleId, ctx);
        }
        if (text.rfind("adc:", 0) == 0 && mesh::parseNodeId(text.substr(4), poleId)) {
            resetInputState();
            const PoleRecord* rec = findPole(ctx, poleId);
            if (!rec || rec->state != PoleRegState::ACTIVE) {
                out.shouldReply = true;
                out.replyText = "Delete aborted: Pole is no longer Active.";
                out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
                return out;
            }
            const auto descendants = collectDescendants(ctx, poleId);
            if (!descendants.empty()) {
                out.shouldReply = true;
                out.replyText = "Delete blocked: " + std::to_string(descendants.size()) +
                                " active downstream child/descendant Pole(s) still depend on " +
                                mesh::formatNodeId(poleId) + ".";
                out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
                return out;
            }
            out.shouldReply = true;
            out.action = RouterActionType::DELETE_POLE;
            out.targetPoleId = poleId;
            out.replyText = "Queueing deletion for Pole " + mesh::formatNodeId(poleId) + "...";
            return out;
        }
        if (text.rfind("dv:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            return buildDeletedDetail(poleId, ctx);
        }
        if (text.rfind("dr:", 0) == 0 && mesh::parseNodeId(text.substr(3), poleId)) {
            resetInputState();
            out.shouldReply = true;
            out.action = RouterActionType::RESTORE_POLE;
            out.targetPoleId = poleId;
            out.replyText = "Restoring Deleted Pole " + mesh::formatNodeId(poleId) + "...";
            return out;
        }
        if (text.rfind("drr:", 0) == 0 && mesh::parseNodeId(text.substr(4), poleId)) {
            const PoleRecord* rec = findPole(ctx, poleId);
            if (!rec || rec->state != PoleRegState::DELETED) {
                out.shouldReply = true;
                out.replyText = "Deleted Pole record not found.";
                out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
                return out;
            }
            resetInputState();
            stagedPoleId_ = poleId;
            stagedIsReregister_ = true;
            inputState_ = AdminInputState::AWAITING_POLE_NAME;
            out.shouldReply = true;
            out.replyText = "Step 1/4: Re-registering Deleted Pole " + mesh::formatNodeId(poleId) +
                            "\nSend new Pole Name (1-32 characters), or /cancel:";
            return out;
        }

        out.shouldReply = true;
        out.replyText = "Unknown or unsupported menu action.";
        out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
        return out;
    }

    // Text commands
    if (text == "/start" || text == "/menu" || text == "menu") {
        resetInputState();
        return buildMainMenu(ctx);
    }
    if (text == "/status") {
        resetInputState();
        return buildStatusReply(ctx);
    }
    if (text == "/wifi") {
        resetInputState();
        return buildWifiMenu(ctx);
    }
    if (text == "/lora") {
        resetInputState();
        return buildLoraReply(ctx);
    }
    if (text == "/pending") {
        resetInputState();
        return buildPendingList(0, ctx);
    }
    if (text == "/poles") {
        resetInputState();
        return buildActiveList(0, ctx);
    }
    if (text == "/deleted") {
        resetInputState();
        return buildDeletedList(0, ctx);
    }
    if (text == "/mesh") {
        resetInputState();
        return buildMeshTopology(0, ctx);
    }
    if (text == "/cmds") {
        resetInputState();
        return buildCommandStatusList(0, ctx);
    }
    if (text == "/ota") {
        resetInputState();
        return buildOtaMenu(ctx);
    }
    if (text.rfind("/set_ssid ", 0) == 0 ||
        text.rfind("/set_pass ", 0) == 0 ||
        text.rfind("/set_wifi ", 0) == 0) {
        resetInputState();
        return handleDirectWifiCommand(text, ctx);
    }

    if (inputState_ != AdminInputState::NONE) {
        return handlePendingInput(text, ctx);
    }

    out.shouldReply = true;
    out.replyText = "Unrecognized command. Use /menu to open Gateway controls.";
    out.inlineKeyboardJson = buildMainMenuKeyboardJson(ctx);
    return out;
}

} // namespace mscb
