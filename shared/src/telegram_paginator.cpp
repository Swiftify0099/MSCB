#include "telegram_paginator.h"

#include <algorithm>
#include <cstdio>

namespace mscb {
namespace telegram {

bool TelegramPaginator::isValidCallbackData(const std::string& callbackData) {
    const size_t bytes = callbackData.size();
    return bytes >= kMinCallbackDataBytes && bytes <= kMaxCallbackDataBytes;
}

std::string TelegramPaginator::escapeJsonString(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char ch : input) {
        switch (ch) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    return out;
}

std::string PaginatedKeyboardResult::toInlineKeyboardJson() const {
    std::string json = "[";
    for (size_t r = 0; r < rows.size(); ++r) {
        if (r > 0) {
            json += ",";
        }
        json += "[";
        for (size_t c = 0; c < rows[r].size(); ++c) {
            if (c > 0) {
                json += ",";
            }
            json += "{\"text\":\"";
            json += TelegramPaginator::escapeJsonString(rows[r][c].label);
            json += "\",\"callback_data\":\"";
            json += TelegramPaginator::escapeJsonString(rows[r][c].callbackData);
            json += "\"}";
        }
        json += "]";
    }
    json += "]";
    return json;
}

PaginatedKeyboardResult TelegramPaginator::buildPage(
    const std::vector<MenuButtonItem>& items,
    size_t requestedPage,
    const PaginationOptions& options) {
    PaginatedKeyboardResult res;
    res.totalItems = items.size();

    // Validate all item labels and callback_data payloads upfront
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].label.empty()) {
            res.error = "Inline keyboard button label cannot be empty.";
            return res;
        }
        if (!isValidCallbackData(items[i].callbackData)) {
            char buf[96];
            std::snprintf(buf, sizeof(buf),
                          "Button %u callback_data violates 1..%u byte limit (%u bytes).",
                          static_cast<unsigned>(i),
                          static_cast<unsigned>(kMaxCallbackDataBytes),
                          static_cast<unsigned>(items[i].callbackData.size()));
            res.error = buf;
            return res;
        }
    }

    if (!isValidCallbackData(options.noopCallback)) {
        res.error = "Invalid noop callback_data.";
        return res;
    }

    const bool hasBack = !options.backLabel.empty() && !options.backCallback.empty();
    if (hasBack && !isValidCallbackData(options.backCallback)) {
        res.error = "Back button callback_data exceeds 64-byte limit.";
        return res;
    }

    // Reserve footer slots (Prev, Page X/Y, Next, plus optional Back)
    const size_t maxAllowedItemButtons =
        (kMaxInlineButtonsPerMsg > kMaxReservedFooterButtons)
            ? (kMaxInlineButtonsPerMsg - kMaxReservedFooterButtons)
            : 1;

    size_t effectivePageSize = options.pageSize == 0 ? 1 : options.pageSize;
    if (effectivePageSize > maxAllowedItemButtons) {
        effectivePageSize = maxAllowedItemButtons;
    }
    res.effectivePageSize = effectivePageSize;

    size_t columns = options.columnsPerRow == 0 ? 1 : options.columnsPerRow;
    if (columns > kMaxButtonsPerRow) {
        columns = kMaxButtonsPerRow;
    }

    res.totalPages = items.empty()
        ? 1
        : ((items.size() + effectivePageSize - 1) / effectivePageSize);

    res.currentPage = (requestedPage >= res.totalPages) ? (res.totalPages - 1) : requestedPage;

    const size_t startIdx = res.currentPage * effectivePageSize;
    const size_t endIdx   = std::min(items.size(), startIdx + effectivePageSize);

    std::vector<MenuButtonItem> currentRow;
    for (size_t i = startIdx; i < endIdx; ++i) {
        currentRow.push_back(items[i]);
        ++res.totalButtons;
        if (currentRow.size() >= columns) {
            res.rows.push_back(currentRow);
            currentRow.clear();
        }
    }
    if (!currentRow.empty()) {
        res.rows.push_back(currentRow);
        currentRow.clear();
    }

    // Navigation row when multiple pages exist
    if (res.totalPages > 1) {
        std::vector<MenuButtonItem> navRow;
        if (res.currentPage > 0) {
            char cb[80];
            std::snprintf(cb, sizeof(cb), "%s%u",
                          options.pageCallbackPrefix.c_str(),
                          static_cast<unsigned>(res.currentPage - 1));
            if (!isValidCallbackData(cb)) {
                res.error = "Previous navigation callback_data exceeds 64-byte limit.";
                return res;
            }
            navRow.push_back({options.prevLabel, std::string(cb)});
        }

        char pageLabel[32];
        std::snprintf(pageLabel, sizeof(pageLabel), "Page %u/%u",
                      static_cast<unsigned>(res.currentPage + 1),
                      static_cast<unsigned>(res.totalPages));
        navRow.push_back({std::string(pageLabel), options.noopCallback});

        if (res.currentPage + 1 < res.totalPages) {
            char cb[80];
            std::snprintf(cb, sizeof(cb), "%s%u",
                          options.pageCallbackPrefix.c_str(),
                          static_cast<unsigned>(res.currentPage + 1));
            if (!isValidCallbackData(cb)) {
                res.error = "Next navigation callback_data exceeds 64-byte limit.";
                return res;
            }
            navRow.push_back({options.nextLabel, std::string(cb)});
        }

        res.totalButtons += navRow.size();
        res.rows.push_back(navRow);
    }

    if (hasBack) {
        res.rows.push_back({{options.backLabel, options.backCallback}});
        ++res.totalButtons;
    }

    if (res.totalButtons > kMaxInlineButtonsPerMsg) {
        res.error = "Resulting inline keyboard exceeds Telegram 100-button limit.";
        return res;
    }

    res.ok = true;
    return res;
}

std::vector<std::string> TelegramPaginator::splitMessageText(
    const std::string& text,
    size_t maxChars) {
    std::vector<std::string> chunks;
    if (text.empty()) {
        return chunks;
    }
    const size_t limit = (maxChars == 0 || maxChars > kMaxMessageTextChars)
        ? kMaxMessageTextChars
        : maxChars;

    size_t pos = 0;
    while (pos < text.size()) {
        if (text.size() - pos <= limit) {
            chunks.push_back(text.substr(pos));
            break;
        }
        size_t splitAt = text.rfind('\n', pos + limit);
        if (splitAt == std::string::npos || splitAt <= pos) {
            splitAt = pos + limit;
        } else {
            ++splitAt; // include newline in current chunk
        }
        chunks.push_back(text.substr(pos, splitAt - pos));
        pos = splitAt;
    }
    return chunks;
}

} // namespace telegram
} // namespace mscb
