#include "sx1278_rx_diag.h"

namespace mscb {
namespace lora {

const char* sx1278PollOutcomeToString(Sx1278PollOutcome outcome) {
    switch (outcome) {
        case Sx1278PollOutcome::NO_RX_DONE:           return "NO_RX_DONE";
        case Sx1278PollOutcome::SPI_VERSION_MISMATCH: return "SPI_VERSION_MISMATCH";
        case Sx1278PollOutcome::CRC_ERROR_IRQ:        return "CRC_ERROR_IRQ";
        case Sx1278PollOutcome::ZERO_BYTE_PACKET:     return "ZERO_BYTE_PACKET";
        case Sx1278PollOutcome::TRUNCATED_FIFO_READ:  return "TRUNCATED_FIFO_READ";
        case Sx1278PollOutcome::FRAME_READ_OK:        return "FRAME_READ_OK";
        default:                                      return "UNKNOWN";
    }
}

namespace {

void snapshotEventRegisters(ISx1278RxBus& bus,
                            uint8_t regVersion,
                            uint8_t regOpMode,
                            uint8_t regIrqFlags,
                            Sx1278RxDiagState& state) {
    state.regVersion           = regVersion;
    state.regOpMode            = regOpMode;
    state.regIrqFlags          = regIrqFlags;
    state.regRxNbBytes         = bus.readRegister(sx1278::kRegRxNbBytes);
    state.regFifoRxCurrentAddr = bus.readRegister(sx1278::kRegFifoRxCurrentAddr);
    state.rawRssiRegister      = bus.readRegister(sx1278::kRegPktRssiValue);
    state.rawSnrRegister       = static_cast<int8_t>(bus.readRegister(sx1278::kRegPktSnrValue));
    state.suspiciousRssiZero   = (state.rawRssiRegister == 0);
}

} // namespace

Sx1278PollOutcome pollSx1278OneFrame(ISx1278RxBus& bus,
                                      uint8_t* outBuf,
                                      size_t maxBufLen,
                                      size_t& outLen,
                                      Sx1278RxDiagState& state) {
    outLen = 0;

    const uint8_t regVersion  = bus.readRegister(sx1278::kRegVersion);
    const uint8_t regOpMode   = bus.readRegister(sx1278::kRegOpMode);
    const uint8_t regIrqFlags = bus.readRegister(sx1278::kRegIrqFlags);

    state.liveRegVersion  = regVersion;
    state.liveRegOpMode   = regOpMode;
    state.liveRegIrqFlags = regIrqFlags;

    // 1. Validate SX1278 silicon revision (0x12) before trusting any SPI RX state.
    if (regVersion != sx1278::kExpectedSiliconVersion) {
        state.spiVersionMismatch = true;
        ++state.spiVersionMismatchCount;
        snapshotEventRegisters(bus, regVersion, regOpMode, regIrqFlags, state);
        state.packetSizeFromParsePacket = 0;
        state.availableBeforeRead       = 0;
        state.availableAfterRead        = 0;
        state.bytesActuallyRead         = 0;
        state.boundedExpectedBytes      = 0;
        state.calculatedRssi            = -164;
        state.calculatedSnr             = 0.0f;
        return Sx1278PollOutcome::SPI_VERSION_MISMATCH;
    }
    state.spiVersionMismatch = false;

    if ((regIrqFlags & sx1278::kIrqRxDone) != 0) {
        ++state.rxDoneIrqCount;
    }

    // 2. Check hardware CRC error IRQ BEFORE parsePacket() clears REG_IRQ_FLAGS.
    if ((regIrqFlags & sx1278::kIrqPayloadCrcError) != 0) {
        snapshotEventRegisters(bus, regVersion, regOpMode, regIrqFlags, state);
        state.packetSizeFromParsePacket = 0;
        state.availableBeforeRead       = 0;
        state.availableAfterRead        = 0;
        state.bytesActuallyRead         = 0;
        state.boundedExpectedBytes      = 0;
        state.calculatedRssi            = static_cast<int16_t>(bus.packetRssi());
        state.calculatedSnr             = bus.packetSnr();
        ++state.crcErrorIrqCount;

        // Clear only RX-related IRQ bits, do not touch TX_DONE if set, and keep RX_CONTINUOUS alive.
        bus.writeRegister(sx1278::kRegIrqFlags,
                          static_cast<uint8_t>(sx1278::kIrqRxDone | sx1278::kIrqPayloadCrcError));
        if ((regOpMode & 0x87U) != sx1278::kExpectedRxMode) {
            bus.enterRxContinuous();
            ++state.modeDriftRecoveryCount;
        }
        return Sx1278PollOutcome::CRC_ERROR_IRQ;
    }

    // 3. Do NOT call LoRa.parsePacket() when RX_DONE is absent: sandeepmistry/LoRa 0.8.0
    //    overwrites MODE_RX_CONTINUOUS (0x85) into MODE_RX_SINGLE (0x86) on idle parsePacket().
    if ((regIrqFlags & sx1278::kIrqRxDone) == 0) {
        ++state.noRxDoneCount;
        if ((regOpMode & 0x87U) != sx1278::kExpectedRxMode) {
            bus.enterRxContinuous();
            ++state.modeDriftRecoveryCount;
        }
        return Sx1278PollOutcome::NO_RX_DONE;
    }

    // 4. RX_DONE set and CRC OK: snapshot pre-parse registers before parsePacket() clears IRQ_FLAGS.
    snapshotEventRegisters(bus, regVersion, regOpMode, regIrqFlags, state);

    const int packetSize = bus.parsePacket();
    state.packetSizeFromParsePacket = packetSize;
    state.availableBeforeRead       = bus.available();
    state.bytesActuallyRead         = 0;

    if (!outBuf || maxBufLen == 0) {
        for (int drain = 0; drain < 255 && bus.available() > 0; ++drain) {
            if (bus.readByte() < 0) {
                ++state.negativeReadCount;
                break;
            }
            ++state.fifoDrainCount;
        }
        state.availableAfterRead   = bus.available();
        state.boundedExpectedBytes = 0;
        state.calculatedRssi       = static_cast<int16_t>(bus.packetRssi());
        state.calculatedSnr        = bus.packetSnr();
        bus.enterRxContinuous();
        ++state.zeroBytePacketCount;
        return Sx1278PollOutcome::ZERO_BYTE_PACKET;
    }

    int cap = (maxBufLen < 255U) ? static_cast<int>(maxBufLen) : 255;
    int boundedExpected = (packetSize > 0) ? ((packetSize < cap) ? packetSize : cap) : 0;
    state.boundedExpectedBytes = static_cast<uint16_t>(boundedExpected);

    size_t readLen = 0;
    while (static_cast<int>(readLen) < boundedExpected) {
        const int avail = bus.available();
        if (avail <= 0) {
            break;
        }
        const int b = bus.readByte();
        if (b < 0) {
            ++state.negativeReadCount;
            break;
        }
        outBuf[readLen++] = static_cast<uint8_t>(b);
    }
    state.bytesActuallyRead = static_cast<uint16_t>(readLen);

    for (int drain = 0; drain < 255; ++drain) {
        if (bus.available() <= 0) {
            break;
        }
        if (bus.readByte() < 0) {
            ++state.negativeReadCount;
            break;
        }
        ++state.fifoDrainCount;
    }
    state.availableAfterRead = bus.available();
    state.calculatedRssi     = static_cast<int16_t>(bus.packetRssi());
    state.calculatedSnr      = bus.packetSnr();

    // Always restore MODE_RX_CONTINUOUS immediately after FIFO drain because parsePacket() called idle().
    bus.enterRxContinuous();

    if (packetSize <= 0) {
        ++state.zeroBytePacketCount;
        outLen = 0;
        return Sx1278PollOutcome::ZERO_BYTE_PACKET;
    }

    if (static_cast<int>(readLen) < boundedExpected || (packetSize > cap && readLen == 0)) {
        ++state.truncatedSpiFifoReadCount;
        outLen = readLen;
        return Sx1278PollOutcome::TRUNCATED_FIFO_READ;
    }

    outLen = readLen;
    ++state.rxFrameReadOkCount;
    return Sx1278PollOutcome::FRAME_READ_OK;
}

} // namespace lora
} // namespace mscb
