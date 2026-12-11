#pragma once

#include <HardwareSerial.h>

// Single UART1 owner for both radar drivers (two HardwareSerial(1) objects
// corrupt the ESP32 UART driver when both .cpp files are linked).
HardwareSerial &radarUart();
