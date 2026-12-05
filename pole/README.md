# Pole Firmware Directory (Reserved for Phases 2-5)

This directory is intentionally separated from `gateway/` for the Pole hardware target:

- **Target MCU**: ESP32 DevKit
- **Radio**: LoRa RA-02 (433 MHz, identical RF parameters in `shared/include/lora_radio_config.h`)
- **Actuator**: Street light Relay
- **Sensor**: ZMPT101B AC Voltage Sensor

Per Phase 1 strict scope rules, Pole mesh networking, registration, control, telemetry/scheduling, and OTA are NOT implemented in Phase 1 and will be added in Phases 2–5.
