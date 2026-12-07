#pragma once

/**
 * @file telegram_paginator.h
 * @brief Reusable Telegram inline-keyboard pagination & API limit enforcer.
 *
 * Dynamically splits arbitrarily large button collections (such as future
 * Registered Pole directories) into valid Telegram InlineKeyboardMarkup pages
 * while strictly enforcing verified Telegram Bot API limits:
 *  - callback_data: 1..64 UTF-8 bytes
 *  - total inline buttons per message: <= 100
 *  - buttons per row: <= 8
 *  - message text length: <= 4096 UTF-8 characters
 */

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

#include "telegram_limits.h"

namespace mscb {
namespace telegram {

struct MenuButtonItem {
    std::string label;
    std::string callbackData;
};

struct PaginationOptions {
    std::string pageCallbackPrefix; // e.g. "pg:poles:" -> "pg:poles:0"
    size_t      pageSize      = kDefaultPageSize;
    size_t      columnsPerRow = kDefaultColumnsPerRow;
    std::string prevLabel     = "< Prev";
    std::string nextLabel     = "Next >";
    std::string backLabel;          // Empty = omit Back button
    std::string backCallback;
    std::string noopCallback  = "pg:noop";
};

struct PaginatedKeyboardResult {
    bool ok = false;
    std::string error;

    size_t currentPage = 0;
    size_t totalPages  = 1;
    size_t totalItems  = 0;
    size_t effectivePageSize = 0;
    size_t totalButtons = 0;

    std::vector<std::vector<MenuButtonItem>> rows;

    // Serializes `rows` as a JSON array of arrays compatible with
    // UniversalTelegramBot::sendMessageWithReplyKeyboard (InlineKeyboard).
    std::string toInlineKeyboardJson() const;
};

class TelegramPaginator {
public:
    static bool isValidCallbackData(const std::string& callbackData);
    static std::string escapeJsonString(const std::string& input);
    static bool isValidUtf8(const std::string& input);
    static size_t utf8CharCount(const std::string& input);
    static std::string truncateUtf8Bytes(const std::string& input, size_t maxBytes);

    static PaginatedKeyboardResult buildPage(
        const std::vector<MenuButtonItem>& items,
        size_t requestedPage,
        const PaginationOptions& options);

    static std::vector<std::string> splitMessageText(
        const std::string& text,
        size_t maxChars = kMaxMessageTextChars);
};

} // namespace telegram
} // namespace mscb
