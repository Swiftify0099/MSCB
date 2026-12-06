#include <Arduino.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <Network.h>
#include <NetworkClientSecure.h>
#include <Update.h>
#include <WiFi.h>
#include <SPI.h>
#include "src/gateway_app.h"

namespace {
mscb::GatewayApp gGateway;
}

void setup() {
    gGateway.begin();
}

void loop() {
    gGateway.loop();
}
