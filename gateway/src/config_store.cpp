#include "config_store.h"
#include "app_config.h"

#include <cctype>
#include <cstdio>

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

#if !defined(MSCB_NATIVE_TEST)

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

    // Optional build-time bootstrap (only when NVS has no stored entry yet)
    if (gwId.isEmpty()) {
        gwId = strlen(MSCB_GATEWAY_ID) > 0 ? String(MSCB_GATEWAY_ID) : String(deriveDefaultGatewayId().c_str());
        prefs.putString(kKeyGatewayId, gwId);
    }
    if (ssid.isEmpty() && strlen(MSCB_DEFAULT_WIFI_SSID) > 0) {
        ssid = MSCB_DEFAULT_WIFI_SSID;
        pass = MSCB_DEFAULT_WIFI_PASSWORD;
        prefs.putString(kKeyWifiSsid, ssid);
        prefs.putString(kKeyWifiPass, pass);
    }
    if (token.isEmpty() && strlen(MSCB_TELEGRAM_BOT_TOKEN) > 0) {
        token = MSCB_TELEGRAM_BOT_TOKEN;
        prefs.putString(kKeyTgToken, token);
    }
    if (admin.isEmpty() && strlen(MSCB_TELEGRAM_ADMIN_CHAT_ID) > 0) {
        admin = MSCB_TELEGRAM_ADMIN_CHAT_ID;
        prefs.putString(kKeyTgAdmin, admin);
    }
    if (meshK.isEmpty() && strlen(MSCB_MESH_AES_KEY_HEX) == 32) {
        meshK = MSCB_MESH_AES_KEY_HEX;
        prefs.putString(kKeyMeshKey, meshK);
    }

    prefs.end();

    config_.gatewayId           = gwId.c_str();
    config_.wifiSsid            = ssid.c_str();
    config_.wifiPassword        = pass.c_str();
    config_.telegramBotToken    = token.c_str();
    config_.telegramAdminChatId = admin.c_str();
    config_.meshAesKeyHex       = meshK.c_str();
    config_.meshBootEpoch       = epoch;
    config_.tzOffsetSec         = prefs.getInt(kKeyTzOffset, MSCB_DEFAULT_TZ_OFFSET_SEC);
    config_.gwOtaUrl            = prefs.getString(kKeyGwOtaUrl, "").c_str();
    config_.poleOtaUrl          = prefs.getString(kKeyPoleOtaUrl, "").c_str();
    config_.gwOtaPendingVerify  = prefs.getBool(kKeyGwOtaPend, false);

    Serial.printf("[Config] Loaded NVS: gw_id=%s ssid=%s pass=%s tg_token=%s tg_admin=%s mesh_key=%s epoch=%lu\n",
                  config_.gatewayId.c_str(),
                  config_.wifiSsid.empty() ? "<unset>" : config_.wifiSsid.c_str(),
                  redactSecret(config_.wifiPassword).c_str(),
                  redactSecret(config_.telegramBotToken).c_str(),
                  config_.telegramAdminChatId.empty() ? "<unset>" : config_.telegramAdminChatId.c_str(),
                  redactSecret(config_.meshAesKeyHex).c_str(),
                  static_cast<unsigned long>(config_.meshBootEpoch));

    if (!config_.hasWifiCredentials() || !config_.hasTelegramCredentials() || !config_.hasMeshKey()) {
        Serial.println("[Config] Provision via USB Serial: "
                       "SET_WIFI <ssid>|<pass>, SET_TOKEN <token>, SET_ADMIN <chat_id>, SET_MESH_KEY <32hex>, SET_GWID <id>");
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
    return true;
}

bool ConfigStore::saveWifiSsid(const std::string& ssid) {
    return saveWifiCredentials(ssid, config_.wifiPassword);
}

bool ConfigStore::saveWifiPassword(const std::string& password) {
    return saveWifiCredentials(config_.wifiSsid, password);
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
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    const size_t written = prefs.putString(kKeyMeshKey, hexKey.c_str());
    prefs.end();
    if (written == 0 && !hexKey.empty()) {
        return false;
    }
    config_.meshAesKeyHex = hexKey;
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
    Preferences prefs;
    if (!prefs.begin(config::kNvsNamespace, false)) {
        return false;
    }
    prefs.putBool(kKeyGwOtaPend, pending);
    prefs.end();
    config_.gwOtaPendingVerify = pending;
    return true;
}

void ConfigStore::pollSerialProvisioning() {
    while (Serial.available() > 0) {
        const char ch = static_cast<char>(Serial.read());
        if (ch == '\r') {
            continue;
        }
        if (ch == '\n') {
            if (!serialBuf_.isEmpty()) {
                handleSerialLine(serialBuf_);
                serialBuf_.clear();
            }
        } else if (serialBuf_.length() < 200) {
            serialBuf_ += ch;
        }
    }
}

void ConfigStore::handleSerialLine(const String& line) {
    String trimmed = line;
    trimmed.trim();
    if (trimmed.isEmpty()) {
        return;
    }

    if (trimmed.startsWith("SET_WIFI ")) {
        String payload = trimmed.substring(9);
        int sep = payload.indexOf('|');
        if (sep < 0) {
            Serial.println("[Provision] Usage: SET_WIFI <ssid>|<password>");
            return;
        }
        std::string ssid = payload.substring(0, sep).c_str();
        std::string pass = payload.substring(sep + 1).c_str();
        auto vSsid = validateWifiSsid(ssid);
        auto vPass = validateWifiPassword(pass);
        if (!vSsid.ok) {
            Serial.printf("[Provision] Invalid SSID: %s\n", vSsid.error);
            return;
        }
        if (!vPass.ok) {
            Serial.printf("[Provision] Invalid Password: %s\n", vPass.error);
            return;
        }
        if (saveWifiCredentials(ssid, pass)) {
            Serial.printf("[Provision] Wi-Fi saved for SSID '%s'. Reboot or reconnect to apply.\n",
                          ssid.c_str());
        } else {
            Serial.println("[Provision] ERROR: Failed to write Wi-Fi NVS.");
        }
        return;
    }

    if (trimmed.startsWith("SET_TOKEN ")) {
        std::string token = trimmed.substring(10).c_str();
        auto v = validateBotToken(token);
        if (!v.ok) {
            Serial.printf("[Provision] Invalid Bot Token: %s\n", v.error);
            return;
        }
        if (saveTelegramBotToken(token)) {
            Serial.println("[Provision] Telegram Bot Token saved to NVS (redacted). Reboot to apply.");
        } else {
            Serial.println("[Provision] ERROR: Failed to save Bot Token.");
        }
        return;
    }

    if (trimmed.startsWith("SET_ADMIN ")) {
        std::string admin = trimmed.substring(10).c_str();
        auto v = validateAdminChatId(admin);
        if (!v.ok) {
            Serial.printf("[Provision] Invalid Admin Chat ID: %s\n", v.error);
            return;
        }
        if (saveTelegramAdminChatId(admin)) {
            Serial.printf("[Provision] Authorized Admin Chat ID '%s' saved to NVS.\n", admin.c_str());
        } else {
            Serial.println("[Provision] ERROR: Failed to save Admin Chat ID.");
        }
        return;
    }

    if (trimmed.startsWith("SET_GWID ")) {
        std::string gwId = trimmed.substring(9).c_str();
        if (gwId.empty() || gwId.size() > config::kMaxGatewayIdLen) {
            Serial.println("[Provision] Invalid Gateway ID length.");
            return;
        }
        if (saveGatewayId(gwId)) {
            Serial.printf("[Provision] Gateway ID saved: %s\n", gwId.c_str());
        }
        return;
    }

    if (trimmed.startsWith("SET_MESH_KEY ")) {
        std::string hexKey = trimmed.substring(13).c_str();
        auto v = validateMeshKeyHex(hexKey);
        if (!v.ok) {
            Serial.printf("[Provision] Invalid Mesh Key: %s\n", v.error);
            return;
        }
        if (saveMeshKeyHex(hexKey)) {
            Serial.println("[Provision] AES-128 Mesh Key saved to NVS (redacted).");
        } else {
            Serial.println("[Provision] ERROR: Failed to save Mesh Key.");
        }
        return;
    }

    if (trimmed.startsWith("SET_TZ ")) {
        const long off = strtol(trimmed.substring(7).c_str(), nullptr, 10);
        if (off < -43200 || off > 50400) {
            Serial.println("[Provision] TZ offset must be between -43200 and +50400 seconds.");
            return;
        }
        if (saveTzOffsetSec(static_cast<int32_t>(off))) {
            Serial.printf("[Provision] Timezone offset saved: %ld s\n", off);
        }
        return;
    }

    if (trimmed.startsWith("SET_GW_OTA_URL ")) {
        std::string url = trimmed.substring(15).c_str();
        if (saveGwOtaUrl(url)) {
            Serial.println("[Provision] Gateway OTA URL saved.");
        }
        return;
    }

    if (trimmed.startsWith("SET_POLE_OTA_URL ")) {
        std::string url = trimmed.substring(17).c_str();
        if (savePoleOtaUrl(url)) {
            Serial.println("[Provision] Pole OTA URL saved.");
        }
        return;
    }

    if (trimmed == "SHOW_CONFIG") {
        Serial.printf("[Provision] gw_id=%s ssid=%s pass=%s tg_token=%s tg_admin=%s mesh_key=%s\n",
                      config_.gatewayId.c_str(),
                      config_.wifiSsid.empty() ? "<unset>" : config_.wifiSsid.c_str(),
                      redactSecret(config_.wifiPassword).c_str(),
                      redactSecret(config_.telegramBotToken).c_str(),
                      config_.telegramAdminChatId.empty() ? "<unset>" : config_.telegramAdminChatId.c_str(),
                      redactSecret(config_.meshAesKeyHex).c_str());
        return;
    }

    Serial.println("[Provision] Commands: SET_WIFI <ssid>|<pass>, SET_TOKEN <token>, SET_ADMIN <chat_id>, SET_MESH_KEY <32hex>, SET_GWID <id>, SHOW_CONFIG");
}

#endif // !MSCB_NATIVE_TEST

} // namespace mscb
