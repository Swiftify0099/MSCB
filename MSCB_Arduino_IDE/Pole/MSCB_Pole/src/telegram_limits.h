#pragma once

/**
 * @file telegram_limits.h
 * @brief Verified Telegram Bot API payload and InlineKeyboardMarkup limits.
 *
 * Verified against Telegram Bot API documentation (core.telegram.org/bots/api):
 *  - InlineKeyboardButton.callback_data: 1 to 64 UTF-8 bytes
 *  - sendMessage / editMessageText text: max 4096 UTF-8 characters
 *  - InlineKeyboardMarkup total buttons: practical API cap ~100 buttons
 *    before Telegram returns `400 Bad Request: REPLY_MARKUP_TOO_LONG`
 *  - InlineKeyboardMarkup buttons per row: keep <= 8 (Telegram layout max;
 *    for street-light menus / labels use 1-3 per row for readability)
 */

#include <stddef.h>
#include <stdint.h>

namespace mscb {
namespace telegram {

constexpr size_t kMinCallbackDataBytes     = 1;
constexpr size_t kMaxCallbackDataBytes     = 64;
constexpr size_t kMaxMessageTextChars      = 4096;
constexpr size_t kMaxInlineButtonsPerMsg   = 100;
constexpr size_t kMaxButtonsPerRow         = 8;

// Conservative ESP32-friendly defaults that stay well below the 100-button API
// ceiling and keep serialized JSON comfortably within embedded TLS buffers.
constexpr size_t kDefaultPageSize          = 8;
constexpr size_t kDefaultColumnsPerRow     = 2;
constexpr size_t kMaxReservedFooterButtons = 4; // e.g., Prev, Page, Next, Back

} // namespace telegram
} // namespace mscb
