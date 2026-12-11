#include "radar_uart.h"

HardwareSerial &radarUart() {
  // Function-local so construction is not subject to cross-TU static order.
  static HardwareSerial s_radarUart(1);
  return s_radarUart;
}
