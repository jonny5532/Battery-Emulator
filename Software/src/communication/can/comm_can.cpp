#include "comm_can.h"
#include "../../lib/mcp2515_lite/mcp2515_lite.h"
#include "../../lib/mcp2518fd_lite/mcp2518fd_lite.h"
#include "../../lib/twai_lite/twai_lite.h"
#include "CanReceiver.h"
#include "comm_can.h"
#include "src/datalayer/datalayer.h"
#include "src/devboard/hal/hal.h"
#include "src/devboard/hal/pin_levels.h"
#include "src/devboard/hal/spi_bus.h"
#include "src/devboard/safety/safety.h"
#include "src/devboard/sdcard/sdcard.h"
#include "src/devboard/utils/events.h"
#include "src/devboard/utils/logging.h"
#include "src/devboard/webserver/webserver_can_streaming.h"
#include "utils.h"

#include <algorithm>
#include <map>

volatile CAN_Configuration can_config = {.battery = CAN_NATIVE,
                                         .inverter = CAN_NATIVE,
                                         .battery_double = CAN_ADDON_MCP2515,
                                         .battery_triple = CAN_ADDON_MCP2515,
#ifndef SMALL_FLASH_DEVICE
                                         .charger = CAN_NATIVE,
#endif  // SMALL_FLASH_DEVICE
                                         .shunt = CAN_NATIVE};

struct CanReceiverRegistration {
  CanReceiver* receiver;
  CAN_Speed speed;
};

static std::multimap<CAN_Interface, CanReceiverRegistration> can_receivers;

static void receive_frame_can_native();
static void receive_frame_can_addon();
static void receive_frame_canfd_addon();
static void receive_frame_canfd_addon_2();
static void map_can_frame_to_variable(CAN_frame* rx_frame, CAN_Interface interface);
static void print_can_frame(CAN_frame frame, CAN_Interface interface, frameDirection msgDir);
static uint32_t init_native_can(CAN_Speed speed, gpio_num_t tx_pin, gpio_num_t rx_pin);
static bool begin_canfd();
static bool begin_canfd_2();

void register_can_receiver(CanReceiver* receiver, CAN_Interface interface, CAN_Speed speed) {
  can_receivers.insert({interface, {receiver, speed}});
  DEBUG_PRINTF("CAN receiver registered, total: %d\n", can_receivers.size());
}

static TWAI_Lite twai_lite;
static TWAI_Lite_Speed native_speed;
static CAN_Speed native_can_speed;
static gpio_num_t native_tx_pin = GPIO_NUM_NC;
static gpio_num_t native_rx_pin = GPIO_NUM_NC;

static uint32_t quartz_frequency;

static MCP2515_Lite* can2515 = nullptr;

static MCP2518FD_Lite* canfd = nullptr;
static MCP2518FD_Lite_Speed settings2517;
static uint8_t canfd_clko_div = 3;
static MCP2518FD_Lite* canfd_2 = nullptr;
static MCP2518FD_Lite_Speed settings2517_2;
static uint8_t canfd_2_clko_div = 3;

// The HAL names buses the Arduino way
static spi_host_device_t spi_host_for_bus(uint8_t arduino_bus) {
#ifdef CONFIG_IDF_TARGET_ESP32
  return arduino_bus == VSPI ? SPI3_HOST : SPI2_HOST;
#else
  return arduino_bus == HSPI ? SPI3_HOST : SPI2_HOST;
#endif
}

static bool native_can_initialized = false;

bool init_CAN() {
  // Native CAN (onboard the ESP32)

  auto nativeIt = can_receivers.find(CAN_NATIVE);

  if (nativeIt != can_receivers.end()) {
    auto se_pin = esp32hal->CAN_SE_PIN();
    auto tx_pin = esp32hal->CAN_TX_PIN();
    auto rx_pin = esp32hal->CAN_RX_PIN();

    if (se_pin != GPIO_NUM_NC) {
      if (!esp32hal->alloc_pins("CAN", se_pin)) {
        return false;
      }
      pinMode(se_pin, OUTPUT);
      digitalWrite(se_pin, OUTPUT_LEVEL(se_pin, LOW));
    }

    if (!esp32hal->alloc_pins("CAN", tx_pin, rx_pin)) {
      return false;
    }

    const uint32_t errorCode = init_native_can(nativeIt->second.speed, tx_pin, rx_pin);
    if (errorCode == 0) {
      native_can_initialized = true;
      logging.println("Native Can ok");
      logging.print("Actual bit rate:    ");
      logging.print(twai_lite.actualBitRate());
      logging.println(" bit/s");
    } else {
      logging.print("Error Native Can: 0x");
      logging.println(errorCode, HEX);
      return false;
    }
  }

  // Add-on CAN interface (via MCP2515)

  auto addonIt = can_receivers.find(CAN_ADDON_MCP2515);
  if (addonIt != can_receivers.end()) {
    auto cs_pin = esp32hal->MCP2515_CS();
    auto int_pin = esp32hal->MCP2515_INT();
    auto sck_pin = esp32hal->MCP2515_SCK();
    auto miso_pin = esp32hal->MCP2515_MISO();
    auto mosi_pin = esp32hal->MCP2515_MOSI();
    auto rst_pin = esp32hal->MCP2515_RST();

#ifdef HW_UNIFIED_S3
    // The bus lines belong to the board config's spi port, which other
    // controllers may share, so only this chip's own pins are reserved here.
    if (!reserve_spi_bus(esp32hal->MCP2515_BUS()) || !esp32hal->alloc_pins("CAN", cs_pin, int_pin)) {
      return false;
    }
#else
    if (!esp32hal->alloc_pins("CAN", cs_pin, int_pin, sck_pin, miso_pin, mosi_pin)) {
      return false;
    }
#endif

    logging.println("Dual CAN Bus (ESP32+MCP2515) selected");

    if (rst_pin != GPIO_NUM_NC) {
      pinMode(rst_pin, OUTPUT);
      digitalWrite(rst_pin, HIGH);
      delay(100);
      digitalWrite(rst_pin, LOW);
      delay(100);
      digitalWrite(rst_pin, HIGH);
      delay(100);
    }

    can2515 = new MCP2515_Lite(spi_host_for_bus(esp32hal->MCP2515_BUS()), sck_pin, mosi_pin, miso_pin, cs_pin, int_pin);

    quartz_frequency = esp32hal->MCP2515_FREQ();
    if (quartz_frequency == 0) {
      quartz_frequency = can2515->autodetectOscillatorFrequency();
    }

    if (can2515->begin({(int)addonIt->second.speed * 1000UL, quartz_frequency})) {
      logging.println("MCP2515 CAN ok");
    } else {
      logging.println("MCP2515 CAN init failed");
      set_event(EVENT_CANMCP2515_INIT_FAILURE, 1);
      // This will leak, but we have failed and won't try to reinit.
      can2515 = nullptr;
      return false;
    }
  }

  // FD interface(s) (via MCP2518FD)

  auto fdNativeIt = can_receivers.find(CANFD_NATIVE);
  auto fdAddonIt = can_receivers.find(CANFD_ADDON_MCP2518);
  auto fdAddonIt_2 = can_receivers.find(CANFD_ADDON_MCP2518_2);

#ifndef HW_UNIFIED_S3  // there each interface reserves the bus it is on, below
  if (fdNativeIt != can_receivers.end() || fdAddonIt != can_receivers.end() || fdAddonIt_2 != can_receivers.end()) {
    // (The driver sets up the SPI bus)
    auto sck_pin = esp32hal->MCP2517_SCK();
    auto sdo_pin = esp32hal->MCP2517_SDO();
    auto sdi_pin = esp32hal->MCP2517_SDI();

    if (!esp32hal->alloc_pins("CANFD", sck_pin, sdo_pin, sdi_pin)) {
      return false;
    }
  }
#endif

  // If the second CAN FD is in use, init and set its CS high now. Otherwise
  // a pin that defaults low (eg, pulled down) will let the second chip see
  // the first chip's entire init as one long transaction.
  gpio_num_t cs2_pin = GPIO_NUM_NC;
  gpio_num_t int2_pin = GPIO_NUM_NC;
  if (fdAddonIt_2 != can_receivers.end()) {
    cs2_pin = esp32hal->MCP2517_CS2();
    int2_pin = esp32hal->MCP2517_INT2();

    if (!esp32hal->alloc_pins("CANFD2", cs2_pin, int2_pin)) {
      return false;
    }
    gpio_set_level(cs2_pin, 1);
    gpio_set_direction(cs2_pin, GPIO_MODE_OUTPUT);
  }

  if (fdNativeIt != can_receivers.end() || fdAddonIt != can_receivers.end()) {

    auto speed = (fdNativeIt != can_receivers.end()) ? fdNativeIt->second.speed : fdAddonIt->second.speed;

    auto cs_pin = esp32hal->MCP2517_CS();
    auto int_pin = esp32hal->MCP2517_INT();

#ifdef HW_UNIFIED_S3
    if (!reserve_spi_bus(esp32hal->MCP2517_BUS())) {
      return false;
    }
#endif
    if (!esp32hal->alloc_pins("CANFD", cs_pin, int_pin)) {
      return false;
    }

    canfd = new MCP2518FD_Lite(spi_host_for_bus(esp32hal->MCP2517_BUS()), esp32hal->MCP2517_SCK(),
                               esp32hal->MCP2517_SDI(), esp32hal->MCP2517_SDO(), cs_pin, int_pin);

    logging.println("CAN FD add-on (ESP32+MCP2517) selected");

    // Data bit rate is 4x the arbitration bit rate. An f_osc of 0 autodetects.
    auto bitRate = (int)speed * 1000UL;
    settings2517 = {bitRate, bitRate * 4, esp32hal->MCP2517_FREQ()};

    // Set up clock output divider (some hardware uses this for the second CAN FD add-on)
    canfd_clko_div = esp32hal->MCP2517_CLKODIV() & 0x03;

    if (!begin_canfd()) {
      return false;
    }
  }

  if (fdAddonIt_2 != can_receivers.end()) {

    auto cs_pin = cs2_pin;
    auto int_pin = int2_pin;

    auto sck_pin = esp32hal->MCP2517_SCK2();
    auto sdo_pin = esp32hal->MCP2517_SDO2();
    auto sdi_pin = esp32hal->MCP2517_SDI2();

#ifdef HW_UNIFIED_S3
    if (!reserve_spi_bus(esp32hal->MCP2517_BUS2())) {
      return false;
    }
#else
    // Don't init the pins twice if both buses are sharing
    if (esp32hal->MCP2517_BUS() != esp32hal->MCP2517_BUS2()) {
      if (!esp32hal->alloc_pins("CANFD2", sck_pin, sdo_pin, sdi_pin)) {
        return false;
      }
    }
#endif

    canfd_2 =
        new MCP2518FD_Lite(spi_host_for_bus(esp32hal->MCP2517_BUS2()), sck_pin, sdi_pin, sdo_pin, cs_pin, int_pin);

    logging.println("CAN FD add-on 2 (ESP32+MCP2517) selected");

    auto speed = fdAddonIt_2->second.speed;
    auto bitRate = (int)speed * 1000UL;
    // Arbitration bit rate: 250/500 kbit/s, data bit rate: 1/2 Mbit/s
    settings2517_2 = {bitRate, bitRate * 4, esp32hal->MCP2517_FREQ2()};

    if (!begin_canfd_2()) {
      return false;
    }
  }

  return true;
}

static bool begin_canfd() {
  if (!canfd->begin(settings2517, canfd_clko_div)) {
    logging.println("CAN-FD init failed");
    set_event(EVENT_CANMCP2518FD_INIT_FAILURE, 1);
    // This will leak, but we have failed and won't try to reinit.
    canfd = nullptr;
    return false;
  }
  return true;
}

static bool begin_canfd_2() {
  if (!canfd_2->begin(settings2517_2, canfd_2_clko_div)) {
    logging.println("CAN-FD 2 init failed");
    set_event(EVENT_CANMCP2518FD_INIT_FAILURE, 1);
    // This will leak, but we have failed and won't try to reinit.
    canfd_2 = nullptr;
    return false;
  }
  return true;
}

void transmit_can_frame_to_interface(const CAN_frame* tx_frame, CAN_Interface interface) {
  if (!allowed_to_send_CAN) {
    return;
  }
  print_can_frame(*tx_frame, interface, frameDirection(MSG_TX));

#ifdef SDCARD
  if (datalayer.system.info.CAN_SD_logging_active) {
    add_can_frame_to_buffer(*tx_frame, interface, frameDirection(MSG_TX));
  }
#endif

  switch (interface) {
    case CAN_NATIVE: {
      if (tx_frame->DLC > sizeof(TWAI_Lite_Frame::data)) {
        // An FD-length frame cannot be sent on a classic CAN interface (a CAN-FD
        // battery configured on it produces these), and copying it below would
        // overflow frame.data on the stack.
        datalayer.system.info.can_native_send_fail = true;
        break;
      }

      if (tx_frame->FD) {
        //Native does not support CAN-FD, ignore
        break;
      }

      TWAI_Lite_Frame frame;
      copy_can_frame_to_twai_lite_frame(*tx_frame, frame);

      if (!twai_lite.sendFrame(frame)) {
        datalayer.system.info.can_native_send_fail = true;
      }
    } break;
    case CAN_ADDON_MCP2515: {
      if (tx_frame->DLC > sizeof(MCP2515_Lite_Frame::data)) {
        // Same as CAN_NATIVE: an FD-length frame cannot travel over the MCP2515.
        datalayer.system.info.can_2515_send_fail = true;
        break;
      }
      MCP2515_Lite_Frame mcp2515_frame;
      copy_can_frame_to_mcp2515_lite_frame(*tx_frame, mcp2515_frame);

      if (can2515 == nullptr || !can2515->sendFrame(mcp2515_frame)) {
        datalayer.system.info.can_2515_send_fail = true;
      }
    } break;
    case CANFD_NATIVE:
    case CANFD_ADDON_MCP2518: {
      MCP2518FD_Lite_Frame MCP2518Frame;
      copy_can_frame_to_mcp2518fd_lite_frame(*tx_frame, MCP2518Frame);

      if (canfd == nullptr || !canfd->sendFrame(MCP2518Frame)) {
        datalayer.system.info.can_2518_send_fail = true;
      }
    } break;
    case CANFD_ADDON_MCP2518_2: {
      MCP2518FD_Lite_Frame MCP2518Frame;
      copy_can_frame_to_mcp2518fd_lite_frame(*tx_frame, MCP2518Frame);

      if (canfd_2 == nullptr || !canfd_2->sendFrame(MCP2518Frame)) {
        datalayer.system.info.can_2518_2_send_fail = true;
      }
    } break;
    default:
      // Invalid interface sent with function call. TODO: Raise event that coders messed up
      break;
  }
}

// Receive functions
void receive_can() {
  if (native_can_initialized) {
    receive_frame_can_native();  // Receive CAN messages from native CAN port
  }

  if (can2515) {
    receive_frame_can_addon();  // Receive CAN messages on add-on MCP2515 chip
  }

  if (canfd) {
    receive_frame_canfd_addon();  // Receive CAN-FD messages.
  }

  if (canfd_2) {
    receive_frame_canfd_addon_2();  // Receive CAN-FD messages on 2nd CAN-FD add-on.
  }
}

static void
receive_frame_can_native() {  // This section checks if we have a complete CAN message incoming on native CAN port
  TWAI_Lite_Frame frame;

  uint8_t count = 0;
  while (count++ < 16 && twai_lite.receiveFrame(frame)) {
    CAN_frame rx_frame = {};
    copy_twai_lite_frame_to_can_frame(frame, rx_frame);

    //message incoming, pass it on to the handler
    map_can_frame_to_variable(&rx_frame, CAN_NATIVE);
  }

  // errorFlags() is a latched read-clear mask of what set the error status
  // since the last poll (ERR_BUS_OFF is reported once per bus-off event).
  const uint8_t can_err_flags = twai_lite.errorFlags();
  if (can_err_flags) {
    datalayer.system.info.can_native_bus_error = true;
    logging.printf("Native CAN errors: %s%s%s (tec=%u rec=%u rxHealth=%u)\n",
                   (can_err_flags & TWAI_Lite::ERR_EWL) ? "EWL " : "",
                   (can_err_flags & TWAI_Lite::ERR_BUS_OFF) ? "BUS_OFF " : "",
                   (can_err_flags & TWAI_Lite::ERR_RX_EWL) ? "RX_EWL" : "", twai_lite.tec(), twai_lite.rec(),
                   twai_lite.rxHealth());
    if (can_err_flags & TWAI_Lite::ERR_BUS_OFF) {
      // The controller stays offline after a bus-off until recovery is
      // started. Recovery rejoins the bus once it has seen 128 x 11
      // recessive bits; frames sent meanwhile are queued.
      logging.println("Native CAN: starting bus-off recovery");
      twai_lite.recover();
    }
  }

  // Diagnostic heartbeat: log the CAN health every 10 s so slow climbs and
  // recoveries are visible even without a latched error. rxHealth is the
  // software REC mirror (see TWAI_Lite::rxHealth): it keeps climbing where
  // the hardware rec can't, because the errata resets keep zeroing it.
  // static uint32_t last_health_log_ms = 0;
  // if (millis() - last_health_log_ms >= 10000) {
  //   last_health_log_ms = millis();
  //   logging.printf("Native CAN health: tec=%u rec=%u rxHealth=%u resets=%u\n", twai_lite.tec(), twai_lite.rec(),
  //                  twai_lite.rxHealth(), (unsigned)twai_lite.periphResetCount());
  // }
}

static void
receive_frame_can_addon() {  // This section checks if we have a complete CAN message incoming on add-on CAN port
  MCP2515_Lite_Frame rx_frame;
  CAN_frame full_frame;

  int count = 0;
  while (count++ < 16 && can2515->receiveFrame(rx_frame)) {
    copy_mcp2515_lite_frame_to_can_frame(rx_frame, full_frame);
    map_can_frame_to_variable(&full_frame, CAN_ADDON_MCP2515);
  }

  if (can2515->hasErrors()) {
    datalayer.system.info.can_2515_bus_error = true;
  }
}

static void _receive_frame_canfd(MCP2518FD_Lite* canfd, bool first) {
  MCP2518FD_Lite_Frame MCP2518frame;
  int count = 0;
  while (count++ < 16 && canfd->receiveFrame(MCP2518frame)) {
    CAN_frame rx_frame;
    copy_mcp2518fd_lite_frame_to_can_frame(MCP2518frame, rx_frame);
    //message incoming, pass it on to the handler
    if (first) {
      map_can_frame_to_variable(&rx_frame, CANFD_ADDON_MCP2518);
      map_can_frame_to_variable(&rx_frame, CANFD_NATIVE);
    } else {
      map_can_frame_to_variable(&rx_frame, CANFD_ADDON_MCP2518_2);
    }
  }

  if (canfd->hasErrors()) {
    if (first) {
      datalayer.system.info.can_2518_bus_error = true;
    } else {
      datalayer.system.info.can_2518_2_bus_error = true;
    }
  }
}

static void receive_frame_canfd_addon() {
  _receive_frame_canfd(canfd, true);
}

static void receive_frame_canfd_addon_2() {
  _receive_frame_canfd(canfd_2, false);
}

// Support functions
static void print_can_frame(CAN_frame frame, CAN_Interface interface, frameDirection msgDir) {

  if (datalayer.system.info.CAN_usb_logging_active) {
    // Build the whole line first, then write it in one go - and only if the TX
    // buffer has room. This path runs in the core task: a blocked/slow USB host
    // must never stall it (EVENT_TASK_OVERRUN). Frames that don't fit are
    // counted and reported as a gap marker once the port drains.
    static char usb_line[288];  // header + up to 64 CAN-FD data bytes at 3 chars each
    static uint32_t usb_frames_dropped = 0;
    unsigned long currentTime = millis();
    size_t size = snprintf(usb_line, sizeof(usb_line), "(%lu.%02lu) %s%d %lX [%u] ", currentTime / 1000,
                           (currentTime % 1000) / 10, (msgDir == MSG_RX) ? "RX" : "TX",
                           (msgDir == MSG_RX) ? (int)(interface * 2) : (int)(interface * 2) + 1, frame.ID, frame.DLC);
    for (uint8_t i = 0; i < frame.DLC; i++) {
      size += snprintf(usb_line + size, sizeof(usb_line) - size, (i < frame.DLC - 1) ? "%02X " : "%02X\r\n",
                       frame.data.u8[i]);
    }
    if (frame.DLC == 0) {
      size += snprintf(usb_line + size, sizeof(usb_line) - size, "\r\n");
    }

    if ((size_t)Serial.availableForWrite() >= size) {
      if (usb_frames_dropped > 0) {
        char marker[48];
        int marker_len =
            snprintf(marker, sizeof(marker), "[%lu CAN frames not printed]\r\n", (unsigned long)usb_frames_dropped);
        if ((size_t)Serial.availableForWrite() >= size + (size_t)marker_len) {
          Serial.write((const uint8_t*)marker, marker_len);
          usb_frames_dropped = 0;
        }
      }
      Serial.write((const uint8_t*)usb_line, size);
    } else {
      usb_frames_dropped++;
    }
  }

  if (datalayer.system.info.can_streaming_active) {
    stream_can_frame(frame, interface, msgDir);
  }
}

static void map_can_frame_to_variable(CAN_frame* rx_frame, CAN_Interface interface) {
  if (interface !=
      CANFD_NATIVE) {  //Avoid printing twice due to receive_frame_canfd_addon sending to both FD interfaces
    //TODO: This check can be removed later when refactored to use inline functions for logging
    print_can_frame(*rx_frame, interface, frameDirection(MSG_RX));
  }

#ifdef SDCARD
  if (datalayer.system.info.CAN_SD_logging_active) {
    if (interface !=
        CANFD_NATIVE) {  //Avoid printing twice due to receive_frame_canfd_addon sending to both FD interfaces
      //TODO: This check can be removed later when refactored to use inline functions for logging
      add_can_frame_to_buffer(*rx_frame, interface, frameDirection(MSG_RX));
    }
  }
#endif

  // Send the frame to all the receivers registered for this interface.
  auto receivers = can_receivers.equal_range(interface);

  for (auto it = receivers.first; it != receivers.second; ++it) {
    auto& receiver = it->second;
    receiver.receiver->receive_can_frame(rx_frame);
  }
}

// For formatting CAN frames considerably faster than using snprintf
static const char* hex = "0123456789abcdef";

static char* put_hex(char* ptr, uint32_t value, uint8_t digits) {
  for (int i = digits - 1; i >= 0; i--) {
    *ptr++ = hex[(value >> (i * 4)) & 0x0f];
  }
  return ptr;
}

static char* put_time(char* ptr, unsigned long time) {
  // Wrap around after 100000 seconds (about 27.7 hours)
  if (time >= 100000000)
    time = time % 100000000;

  char buf[8];
  int i = 0;
  do {
    buf[i++] = (time % 10) + '0';
    time /= 10;
  } while (time > 0);
  while (i > 0) {
    *ptr++ = buf[--i];
    if (i == 3) {
      *ptr++ = '.';
    }
  }
  return ptr;
}

// CAN log formatter: "(12345.678) RX0 123 [8] 01 02 03 ... 0A\n".
size_t format_can_frame(char* buffer, size_t len, const CAN_frame& frame, CAN_Interface interface,
                        frameDirection msgDir) {
  // Worst-case line length: '(' + up-to-8-digit time + optional '.' + ')' + ' '
  // + "RX"/"TX" + channel digit + ' ' + 8-hex ID + ' ' + '[' + 2-digit DLC + ']'
  // + 3 bytes per data byte + '\n'.
  const size_t needed = 1 + 9 + 1 + 1 + 3 + 1 + 8 + 1 + 1 + 2 + 1 + (size_t)frame.DLC * 3 + 1;
  if (needed > len) {
    if (len > 0) {
      buffer[0] = '\0';
    }
    return 0;
  }

  char* ptr = buffer;
  const unsigned long currentTime = millis();
  *ptr++ = '(';
  ptr = put_time(ptr, currentTime);
  *ptr++ = ')';
  *ptr++ = ' ';
  if (msgDir == MSG_RX) {
    *ptr++ = frame.FD ? 'R' : 'r';
    *ptr++ = frame.FD ? 'X' : 'x';
    *ptr++ = '0' + ((int)interface * 2);
  } else {
    *ptr++ = frame.FD ? 'T' : 't';
    *ptr++ = frame.FD ? 'X' : 'x';
    *ptr++ = '1' + ((int)interface * 2);
  }
  *ptr++ = ' ';
  if (frame.ext_ID)
    ptr = put_hex(ptr, frame.ID, 8);
  else
    ptr = put_hex(ptr, frame.ID, 3);
  *ptr++ = ' ';
  *ptr++ = '[';
  if (frame.DLC > 9) {
    *ptr++ = '0' + (frame.DLC / 10);
    *ptr++ = '0' + (frame.DLC % 10);
  } else
    *ptr++ = '0' + (frame.DLC);
  *ptr++ = ']';
  for (int i = 0; i < frame.DLC; i++) {
    *ptr++ = ' ';
    ptr = put_hex(ptr, frame.data.u8[i], 2);
  }
  *ptr++ = '\n';
  *ptr = '\0';
  return (size_t)(ptr - buffer);
}

void stop_can() {
  if (can_receivers.find(CAN_NATIVE) != can_receivers.end()) {
    twai_lite.end();
  }

  if (can2515) {
    can2515->pause(true);
  }

  if (canfd) {
    canfd->pause(true);
  }

  if (canfd_2) {
    canfd_2->pause(true);
  }
}

void restart_can() {
  if (can_receivers.find(CAN_NATIVE) != can_receivers.end()) {
    twai_lite.begin(native_speed, native_tx_pin, native_rx_pin);
  }

  if (can2515) {
    can2515->pause(false);
  }

  if (canfd) {
    canfd->pause(false);
  }

  if (canfd_2) {
    canfd_2->pause(false);
  }
}

// Initialize the native CAN interface with the given speed and pins.
// This can be called repeatedly to change the interface speed (as some
// batteries require).
static uint32_t init_native_can(CAN_Speed speed, gpio_num_t tx_pin, gpio_num_t rx_pin) {
  native_can_speed = speed;
  native_tx_pin = tx_pin;
  native_rx_pin = rx_pin;
  native_speed.bitrate = (uint32_t)speed * 1000UL;

  // (Re)start the CAN interface
  return twai_lite.begin(native_speed, tx_pin, rx_pin) ? 0 : 1;
}

// Change the speed of the given CAN interface. Returns true if successful.
bool change_can_speed(CAN_Interface interface, CAN_Speed speed) {
  if (interface == CAN_Interface::CAN_NATIVE) {
    // Reinitialize the native CAN interface with the new speed
    const uint32_t errorCode = init_native_can(speed, native_tx_pin, native_rx_pin);
    if (errorCode != 0) {
      logging.print("Error Native Can: 0x");
      logging.println(errorCode, HEX);
      return false;
    }
    return true;
  } else if (interface == CAN_Interface::CAN_ADDON_MCP2515 && can2515) {
    can2515->changeSpeed({(int)speed * 1000UL, quartz_frequency});
    return true;
  }

  return false;
}
