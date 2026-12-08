#pragma once

/**
 * @file sx1278_rx_diag.h
 * @brief Portable SX1278/RA-02 register-level RX polling and FIFO diagnostics.
 *
 * Isolates sandeepmistry/LoRa 0.8.0's parsePacket() side effects (which switches
 * an active RX_CONTINUOUS radio into RX_SINGLE when idle, clears IRQ flags before
 * the caller inspects PAYLOAD_CRC_ERROR, and leaves the chip in STDBY after
 * RX_DONE). Usable on both Gateway and Pole and deterministically testable on
 * native targets via ISx1278RxBus.
 */

#include <stddef.h>
#include <stdint.h>

namespace mscb {
namespace lora {

namespace sx1278 {
constexpr uint8_t kRegOpMode              = 0x01;
constexpr uint8_t kRegFifoAddrPtr         = 0x0D;
constexpr uint8_t kRegFifoRxCurrentAddr   = 0x10;
constexpr uint8_t kRegIrqFlags            = 0x12;
constexpr uint8_t kRegRxNbBytes           = 0x13;
constexpr uint8_t kRegPktSnrValue         = 0x19;
constexpr uint8_t kRegPktRssiValue        = 0x1A;
constexpr uint8_t kRegVersion             = 0x42;

constexpr uint8_t kModeLongRange          = 0x80;
constexpr uint8_t kModeStdby              = 0x01;
constexpr uint8_t kModeRxContinuous       = 0x05;
constexpr uint8_t kModeRxSingle           = 0x06;
constexpr uint8_t kExpectedRxMode         = kModeLongRange | kModeRxContinuous; // 0x85

constexpr uint8_t kIrqTxDone              = 0x08;
constexpr uint8_t kIrqPayloadCrcError     = 0x20;
constexpr uint8_t kIrqRxDone              = 0x40;
constexpr uint8_t kExpectedSiliconVersion = 0x12;
} // namespace sx1278

struct Sx1278RxDiagState {
    // Live register status refreshed on every poll
    uint8_t liveRegVersion            = 0;
    uint8_t liveRegOpMode             = 0;
    uint8_t liveRegIrqFlags           = 0;
    bool    spiVersionMismatch        = false;

    // Last RX/IRQ event register & FIFO snapshot (captured BEFORE clearing IRQ)
    int      packetSizeFromParsePacket = 0;
    int      availableBeforeRead       = 0;
    int      availableAfterRead        = 0;
    uint16_t bytesActuallyRead         = 0;
    uint16_t boundedExpectedBytes      = 0;
    uint32_t negativeReadCount         = 0;
    uint32_t fifoDrainCount            = 0;
    uint8_t  rawRssiRegister           = 0;
    int8_t   rawSnrRegister            = 0;
    int16_t  calculatedRssi            = -164;
    float    calculatedSnr             = 0.0f;
    uint8_t  regVersion                = 0;
    uint8_t  regOpMode                 = 0;
    uint8_t  regIrqFlags               = 0;
    uint8_t  regRxNbBytes              = 0;
    uint8_t  regFifoRxCurrentAddr      = 0;
    bool     suspiciousRssiZero        = false;

    // Cumulative stage counters
    uint32_t rxDoneIrqCount            = 0;
    uint32_t noRxDoneCount             = 0;
    uint32_t crcErrorIrqCount          = 0;
    uint32_t zeroBytePacketCount       = 0;
    uint32_t truncatedSpiFifoReadCount = 0;
    uint32_t modeDriftRecoveryCount    = 0;
    uint32_t spiVersionMismatchCount   = 0;
    uint32_t rxFrameReadOkCount        = 0;
};

enum class Sx1278PollOutcome : uint8_t {
    NO_RX_DONE = 0,
    SPI_VERSION_MISMATCH,
    CRC_ERROR_IRQ,
    ZERO_BYTE_PACKET,
    TRUNCATED_FIFO_READ,
    FRAME_READ_OK
};

const char* sx1278PollOutcomeToString(Sx1278PollOutcome outcome);

class ISx1278RxBus {
public:
    virtual ~ISx1278RxBus() = default;
    virtual uint8_t readRegister(uint8_t reg) = 0;
    virtual void writeRegister(uint8_t reg, uint8_t value) = 0;
    virtual int parsePacket() = 0;
    virtual int available() = 0;
    virtual int readByte() = 0;
    virtual int packetRssi() = 0;
    virtual float packetSnr() = 0;
    virtual void enterRxContinuous() = 0;
};

/**
 * @brief Polls SX1278 once, safely draining at most one packet FIFO and preserving
 *        MODE_RX_CONTINUOUS (0x85) while recording register & FIFO diagnostics.
 */
Sx1278PollOutcome pollSx1278OneFrame(ISx1278RxBus& bus,
                                      uint8_t* outBuf,
                                      size_t maxBufLen,
                                      size_t& outLen,
                                      Sx1278RxDiagState& state);

} // namespace lora
} // namespace mscb
