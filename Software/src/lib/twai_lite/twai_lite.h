#pragma once

#include <stdint.h>
#include <Arduino.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_intr_alloc.h"
#include <soc/gpio_sig_map.h>  // TWAI_TX_IDX / TWAI_RX_IDX
#include <soc/soc.h>  // peripheral base addresses
#include <soc/interrupts.h>     // ETS_TWAI_INTR_SOURCE

/* TWAI_Lite: Minimal native CAN (TWAI) driver for the ESP32/ESP32-S3 built-in
 * controller, written in the style of the MCP2515_Lite library.

Features:
 - Non-blocking send/receive using preallocated FreeRTOS queues
 - Interrupt driven: the hardware RX FIFO is drained and queued TX frames are
   loaded in the ISR (no background task is needed, the registers are memory
   mapped unlike SPI on the MCP2515)
 - On-the-fly bit rate changes and pause/resume (stops ACKing)
 - All ESP-IDF ESP32/ESP32-S3 TWAI errata workarounds are included (all but
   the listen only one only exist on, and are only applied to, the ESP32):
     * Bus-off recovery can be blocked by a non-zero REC
                                      (CONFIG_TWAI_ERRATA_FIX_BUS_OFF_REC)
     * Transmit interrupt lost when read on the same APB cycle
                                      (CONFIG_TWAI_ERRATA_FIX_TX_INTR_LOST)
     * Invalid RX frame after a bus error in the data/CRC field
                                      (CONFIG_TWAI_ERRATA_FIX_RX_FRAME_INVALID)
     * RX FIFO corruption once 64 messages are queued
                                      (CONFIG_TWAI_ERRATA_FIX_RX_FIFO_CORRUPT)
     * Dominant error frame sent while in listen only mode
                                      (CONFIG_TWAI_ERRATA_FIX_LISTEN_ONLY_DOM)
 - Direct register access, no dependency on the ESP-IDF TWAI driver

Bit rate notes:
 - The TWAI module clock is the APB clock (80 MHz on most boards).
 - The peripheral prescales BRP by 2, so the BRP register field holds
   (prescaler / 2 - 1) and only even prescalers are valid.

The frame layout matches MCP2515_Lite_Frame/CAN_frame so frames can be
converted with a simple memcpy. The `flags` byte bit 1 marks RTR frames
(bit 0 is the CAN-FD flag, always false on the native TWAI controller).
*/

// Queue depths (in messages)
#ifndef TWAI_LITE_TX_QUEUE_DEPTH
#define TWAI_LITE_TX_QUEUE_DEPTH 25
#endif
// The RX queue must absorb the frames that arrive while its consumer cannot
// run: a flash sector erase (OTA, NVS) blocks tasks for ~25 ms, i.e. up to
// ~100 frames at full 500 kbit/s load. The IRAM ISR keeps draining the
// hardware FIFO meanwhile; 25 entries lost 15-60 frames per erase.
#ifndef TWAI_LITE_RX_QUEUE_DEPTH
#define TWAI_LITE_RX_QUEUE_DEPTH 128
#endif

typedef struct {
  union {
    bool fd;        // CAN-FD flag, always false (native TWAI is classic CAN only)
    uint8_t flags;  // Bit 1 set = RTR (remote) frame
  };
  bool ext;         // false -> standard (11 bit) frame, true -> extended (29 bit)
  uint8_t dlc;      // Data length (0...8)
  uint32_t id;      // Frame identifier
  uint8_t data[8];  // Payload
} TWAI_Lite_Frame;

typedef struct {
  uint32_t bitrate;  // Bits per second, e.g. 500000
} TWAI_Lite_Speed;

class TWAI_Lite {
 public:

  // Initialises and starts the controller
  bool begin(const TWAI_Lite_Speed& speed, gpio_num_t tx_pin, gpio_num_t rx_pin,
             bool listen_only = false);

  // Non-blocking: transmits immediately if the hardware buffer is free and the
  // controller is running, otherwise queues the message
  bool sendFrame(const TWAI_Lite_Frame& msg);

  // Non-blocking: pops a message from the RX queue
  bool receiveFrame(TWAI_Lite_Frame& msg);

  // Non-blocking: reconfigures the controller at the new bit rate. Frames not
  // sent yet are dropped. Returns false if begin() has not succeeded or the
  // bit rate is not achievable.
  bool changeSpeed(const TWAI_Lite_Speed& new_speed);

  // Non-blocking: pauses all communication (and stops acknowledging messages).
  // Frames not sent by then are dropped. Also ends a bus-off.
  void pause(bool paused);

  // Non-blocking: starts bus-off recovery. After a bus-off the controller
  // stays offline (frames sent meanwhile are queued) until this is called;
  // the controller then waits for 128 occurrences of 11 recessive bits
  // before rejoining the bus, and the ISR resumes transmission. Returns false
  // if the controller is not bus-off or recovery is already in progress.
  // ESP32 (with the errata workarounds): recovery is a peripheral reset
  // instead, which rejoins the bus immediately WITHOUT the 128 x 11
  // recessive bit wait; callers should impose their own minimum off time.
  bool recover();

  // Bits returned by errorFlags()
  enum : uint8_t {
    ERR_EWL     = 1 << 0,  // Reached the error warning level: TEC or REC >= 96 (ES)
    ERR_BUS_OFF = 1 << 1,  // Entered bus-off (BS), recover() brings the controller back
    ERR_RX_EWL  = 1 << 2,  // ESP32 only: software REC mirror (rxHealth) reached 96
    ERR_RX_LOST = 1 << 3,  // Received frames were lost (hardware FIFO or RX queue full).
                           // Not a bus error.
  };

  // What happened since the last call (read-clear). Single transient bus errors
  // are not reported, nor are errata peripheral resets (see periphResetCount()).
  // The read and clear run under the spinlock so a bit set by the ISR in between
  // cannot be lost.
  inline uint8_t errorFlags() {
    portENTER_CRITICAL(&_spinlock);
    const uint8_t f = _error_flags;
    _error_flags = 0;
    portEXIT_CRITICAL(&_spinlock);
    return f;
  }

  // Live status: true while at or above the error warning level, or bus-off
  inline bool hasErrorStatus() const { return (statusRegister() & 0xC0) != 0; }

  // Cumulative number of errata peripheral resets performed by the ISR (each
  // drops all pending RX frames). Diagnostics: this is the metric for
  // sustained bus trouble, not a bus-error flag.
  inline uint32_t periphResetCount() const { return _periph_reset_count; }

  // Live error counters (TEC = transmit errors, REC = receive errors)
  inline uint16_t tec() const { return *reg(0x03C) & 0xFF; }  // TX error counter
  inline uint16_t rec() const { return *reg(0x038) & 0xFF; }  // RX error counter

  // Software mirror of the hardware REC: +8 per RX-direction bus error, -1
  // per successfully received frame (0..255, EWL = 96). Unlike rec(), it is
  // not cleared by bus-off recovery, changeSpeed() or pause(); reset by
  // begin().
  //
  // ESP32 only: there the errata peripheral resets keep zeroing the hardware
  // REC. Other chips (ESP32-S3) need no such resets, so the hardware REC is
  // authoritative and is returned instead: the mirror's +8 per error (the
  // hardware mostly counts +1) would latch ERR_RX_EWL at error rates above
  // ~1 in 9 frames while the controller is still healthy (REC 0).
#ifdef CONFIG_IDF_TARGET_ESP32
  inline uint16_t rxHealth() const { return _rec_sw; }
#else
  inline uint16_t rxHealth() const { return rec(); }
#endif

  // Last bus error captured by the ISR from the ECC register (diagnostics).
  // type: 0=bit, 1=form, 2=stuff, 3=other; dir: 0=TX, 1=RX;
  // seg: ECC segment (8=CRC sequence, 10=data, 11=DLC, 25=ACK slot,
  // 27=ACK delimiter, 17=active error flag, ...).
  inline uint8_t lastErrorType() const { return (_last_ecc >> 6) & 0x03; }
  inline uint8_t lastErrorDir() const { return (_last_ecc >> 5) & 0x01; }
  inline uint8_t lastErrorSeg() const { return _last_ecc & 0x1F; }

  // Live bus-off status bit: set from the bus-off until recover() has
  // completed. Use errorFlags() & ERR_BUS_OFF for a latched "bus-off
  // happened" signal.
  inline bool busOff() const { return (statusRegister() & 0x80) != 0; }

  // Raw TWAI status register (RBS/DOS/TBS/TCS/RS/TS/ES/BS bits)
  inline uint32_t statusRegister() const { return *reg(0x008); }

 private:
  // IRAM_ATTR: this accessor and the whole ISR call chain (isr, handleInterrupt,
  // drainRxFifo, startTransfer, startNextFromIsr, errataReset, configure,
  // modeBits) are placed in IRAM and the ISR is allocated with ESP_INTR_FLAG_IRAM. The RX FIFO must keep draining
  // and the errata resets must stay executable while the flash cache is disabled
  // during OTA/flash writes (ESP-IDF does the same with CONFIG_TWAI_ISR_IN_IRAM).
  IRAM_ATTR inline volatile uint32_t* reg(uint32_t offset) const {
    return (volatile uint32_t*)(_base + offset);
  }

  // Operating mode register bits (without reset mode): listen only, single
  // acceptance filter
  IRAM_ATTR inline uint32_t modeBits() const {
    return (_listen_only ? 0x02 : 0) | 0x08;
  }

  static IRAM_ATTR void isr(void* arg);
  IRAM_ATTR void handleInterrupt();     // ISR body: RX drain, TX kick, errata handling
  // Move up to max_frames hardware FIFO frames into the RX queue
  IRAM_ATTR void drainRxFifo(BaseType_t& woken, uint32_t max_frames);
  IRAM_ATTR void startTransfer(const TWAI_Lite_Frame& frame);  // Load HW TX buffer + send
  IRAM_ATTR void startNextFromIsr(BaseType_t& woken);  // ISR: send the next queued frame
  void stop();     // Take the controller off the bus (task context)
  void restart();  // Drop unsent frames, configure and start (task context)
  IRAM_ATTR void configure(uint8_t tec, uint8_t rec);  // Write all config registers, then exit reset mode
  IRAM_ATTR void errataReset();         // Hardware reset of the peripheral + restore config

#ifdef CONFIG_IDF_TARGET_ESP32
  uint32_t _base = DR_REG_CAN_BASE;
#else
  uint32_t _base = DR_REG_TWAI_BASE;
#endif
  bool _listen_only = false;
  uint32_t _btr0 = 0;  // Bit timing register values
  uint32_t _btr1 = 0;

  volatile bool _tx_pending = false;          // A frame is currently in the hardware TX buffer
  volatile bool _running = false;             // Controller is out of reset mode (TX path may run)
  volatile bool _paused = false;
  volatile bool _bus_off = false;             // Bus-off entered; TX path stopped until recovery completes
  volatile bool _recovering = false;          // recover() called, waiting for the controller to rejoin
  volatile uint8_t _error_flags = 0;          // errorFlags() latch
  volatile uint32_t _periph_reset_count = 0;  // errata peripheral resets (diagnostics)
  volatile uint8_t _last_ecc = 0;             // Last ECC register capture (diagnostics)
  volatile uint8_t _rec_sw = 0;               // Software REC mirror (EWL source, see rxHealth)
  volatile uint8_t _rec_isr = 0;              // Hardware REC at the previous interrupt (errata)
  TWAI_Lite_Frame _tx_current = {};           // Copy of the in-flight frame (errata TX retry)

  QueueHandle_t _tx_queue = nullptr;
  QueueHandle_t _rx_queue = nullptr;
  intr_handle_t _isr_handle = nullptr;

  static portMUX_TYPE _spinlock;
};
