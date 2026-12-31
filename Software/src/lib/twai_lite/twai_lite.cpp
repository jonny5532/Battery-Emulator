#include "twai_lite.h"

#include <esp_private/periph_ctrl.h>  // PERIPH_RCC_ATOMIC
#include <hal/twai_ll.h>              // twai_ll_enable_bus_clock/reset_register

//------------------------------------------------------------------------------
//   Register map (extended/PeliCAN layout, offsets from the TWAI base address)
//------------------------------------------------------------------------------

#define REG_MODE        0x000  // reset/listen-only/self-test/filter mode bits
#define REG_CMD         0x004  // transmit/release/clear-overrun command bits
#define REG_STATUS      0x008  // RBS/DOS/TBS/TCS/RS/TS/ES/BS
#define REG_INT_RAW     0x00C  // reading clears the latched interrupts (except RI)
#define REG_INT_ENA     0x010
#define REG_BTR0        0x018  // BRP (divided by 2 in silicon) + SJW
#define REG_BTR1        0x01C  // TSEG1 + TSEG2 + sampling
#define REG_ECC         0x030  // error code capture (type/direction/segment)
#define REG_EWL         0x034
#define REG_REC         0x038
#define REG_TEC         0x03C
#define REG_FRAME_INFO  0x040  // also acceptance code register 0
#define REG_ID_0        0x044  // also ACR1
#define REG_ID_1        0x048  // also ACR2
#define REG_ID_2        0x04C  // also ACR3 / SFF data byte 0
#define REG_ID_3        0x050  // also AMR0 / SFF data byte 1
#define REG_AMR0        0x050
#define REG_RX_MSG_CNT  0x074
#define REG_CDR         0x07C  // clock divider (bit 7 = extended layout on ESP32)

// SFF data bytes live at 0x04C + 4*i, EFF data bytes at 0x054 + 4*i
#define DATA_SFF(i) (0x04C + 4 * (i))
#define DATA_EFF(i) (0x054 + 4 * (i))
// Acceptance code registers 0x040 + 4*i, mask registers 0x050 + 4*i
#define ACR(i) (0x040 + 4 * (i))
#define AMR(i) (0x050 + 4 * (i))

//--- Mode register bits
#define MODE_RM   0x01  // reset mode

//--- Command register bits (write-only)
#define CMD_TR    0x01  // transmit request
#define CMD_RRB   0x04  // release receive buffer
#define CMD_CDO   0x08  // clear data overrun

//--- Status register bits
#define STATUS_RBS  0x01  // receive buffer status (FIFO non-empty)
#define STATUS_DOS  0x02  // data overrun status
#define STATUS_TBS  0x04  // transmit buffer status (buffer free)
#define STATUS_RS   0x10  // receive status (receiving a frame)
#define STATUS_TS   0x20  // transmit status (transmitting a frame)
#define STATUS_ES   0x40  // error status (TEC or REC >= EWL)
#define STATUS_BS   0x80  // bus status (bus-off)
#define STATUS_MS   0x100 // miss status (ESP32S3 only: current RX frame was overrun)

//--- Interrupt bits. Written as the whole register: this also clears the
//--- ESP32 brp_div bit (bit 4), which is never needed as BRP is kept <= 128
#define INT_RI    0x01  // receive
#define INT_TI    0x02  // transmit
#define INT_EI    0x04  // error (warning limit crossed / bus-off entered)
#define INT_BEI   0x80  // bus error
#define INT_ENABLED (INT_RI | INT_TI | INT_EI | INT_BEI)

//--- Clock divider register: CLKOUT disable bit (bit 3 on ESP32, bit 8 on ESP32S3)
#ifdef CONFIG_IDF_TARGET_ESP32
  #define CDR_CLKOUT_OFF 0x08
  #define CDR_EXT_LAYOUT 0x80  // extended (PeliCAN) register layout
#else
  #define CDR_CLKOUT_OFF 0x100
  #define CDR_EXT_LAYOUT 0     // ESP32S3 is always in the extended layout
#endif

//--- The RX-frame-invalid, RX-FIFO-corrupt, bus-off-REC and lost-TX-interrupt
//--- errata only exist on the original ESP32 (ESP-IDF esp32/twai_ll.h). The
//--- ESP32S3 only has the listen-only dominant bit issue.
#ifdef CONFIG_IDF_TARGET_ESP32
  #define TWAI_LITE_ESP32_ERRATA 1
#endif

//--- Frame info byte bits
#define FRAME_RTR  0x40
#define FRAME_EFF  0x80

//--- Error code capture fields
#define ECC_DIR_RX      0x20

#define STD_ID_MASK 0x7FF
#define EXT_ID_MASK 0x1FFFFFFF

//--- Errata: the RX FIFO becomes unrecoverable at 64 messages; reset at 62
#define RX_FIFO_CORRUPT_THRESH 62

//--- The SJW field position differs: ESP32 has it at 7:6, ESP32S3 at 15:14
#ifdef CONFIG_IDF_TARGET_ESP32
  #define SJW_SHIFT 6
#else
  #define SJW_SHIFT 14
#endif

//--- Hardware reset of the peripheral, which leaves it in reset mode with its
//--- interrupts disabled. RCC register writes are shared across peripherals and
//--- cores: PERIPH_RCC_ATOMIC takes the spinlock ESP-IDF uses for them. (Also
//--- used from the ISR on the ESP32, where the twai_ll function is always inline.)
#define TWAI_HW_RESET() \
  do { PERIPH_RCC_ATOMIC() { twai_ll_reset_register(0); } } while (0)

//------------------------------------------------------------------------------

portMUX_TYPE TWAI_Lite::_spinlock = portMUX_INITIALIZER_UNLOCKED;

//------------------------------------------------------------------------------
//   Bit timing calculation
//------------------------------------------------------------------------------

// Finds the BTR0/BTR1 register values for an exact bit rate, with a sample point
// of 85-90%: later sampling is more tolerant of propagation delays on marginal
// buses than the ~75% ESP-IDF default. 16, 20 and 10 time quanta per bit cover
// every CAN_Speed at the 80 MHz APB clock (the TWAI module clock).
static bool calcTiming(uint32_t bitrate, uint32_t& btr0, uint32_t& btr1) {
  if (bitrate == 0) return false;
  const uint32_t clk = getApbFrequency();
  for (const uint32_t tq : {16, 20, 10}) {
    // The peripheral divides the prescaler field by 2, so only even prescalers
    // are possible: this is half the prescaler
    const uint32_t half_div = clk / (2 * tq * bitrate);
    if (half_div < 1 || half_div > 64 || half_div * 2 * tq * bitrate != clk) continue;
    const uint32_t tseg2 = (tq + 4) / 8;
    const uint32_t tseg1 = tq - 1 - tseg2;
    // All fields hold their value minus one (sync jump width = TSEG2)
    btr0 = ((tseg2 - 1) << SJW_SHIFT) | (half_div - 1);
    btr1 = ((tseg2 - 1) << 4) | (tseg1 - 1);
    return true;
  }
  return false;
}

//------------------------------------------------------------------------------
//   Initialisation
//------------------------------------------------------------------------------

bool TWAI_Lite::begin(const TWAI_Lite_Speed& speed, gpio_num_t tx_pin, gpio_num_t rx_pin, bool listen_only) {
  uint32_t btr0, btr1;
  if (!calcTiming(speed.bitrate, btr0, btr1)) {
    return false;  // Bit rate not achievable with this APB clock, keep old config
  }

  // The queues must be in internal RAM for the IRAM ISR, where xQueueCreate()
  // always puts them (portFREERTOS_HEAP_CAPS)
  if (_tx_queue == nullptr) _tx_queue = xQueueCreate(TWAI_LITE_TX_QUEUE_DEPTH, sizeof(TWAI_Lite_Frame));
  if (_rx_queue == nullptr) _rx_queue = xQueueCreate(TWAI_LITE_RX_QUEUE_DEPTH, sizeof(TWAI_Lite_Frame));
  if (_tx_queue == nullptr || _rx_queue == nullptr) return false;

  portENTER_CRITICAL(&_spinlock);
  _btr0 = btr0;
  _btr1 = btr1;
  _listen_only = listen_only;
  _paused = false;
  _error_flags = 0;
  _rec_sw = 0;
  _rec_isr = 0;
  _last_ecc = 0;

  // Enable the clock, and reset the peripheral so that the TX output stays
  // recessive while the pins are routed
  PERIPH_RCC_ATOMIC() {
    twai_ll_enable_bus_clock(0, true);
  }
  stop();
  portEXIT_CRITICAL(&_spinlock);

  // Route the GPIO pins (outside the critical section: pinMode goes through
  // the Arduino peripheral manager). Pull up RX like ESP-IDF so a missing
  // transceiver reads as a recessive (idle) bus rather than noise.
  pinMode(tx_pin, OUTPUT);
  pinMatrixOutAttach(tx_pin, TWAI_TX_IDX, false, false);
  pinMode(rx_pin, INPUT_PULLUP);
  pinMatrixInAttach(rx_pin, TWAI_RX_IDX, false);

  // Install the ISR before the interrupts are enabled by configure(). The ISR
  // chain is IRAM-resident and allocated with ESP_INTR_FLAG_IRAM so it keeps
  // draining the RX FIFO (and can execute the errata resets) while the flash
  // cache is disabled during OTA writes — exactly how ESP-IDF deploys its TWAI
  // ISR. Without IRAM, a CAN interrupt during a flash write either stalls until
  // the write ends or starts executing garbage if the cache drops mid-ISR;
  // the latter desynchronises the FIFO drain (releases without reads) so later
  // frames are read from wrong FIFO slots: valid controller CRC, corrupt data.
  if (_isr_handle == nullptr) {
    if (esp_intr_alloc(ETS_TWAI_INTR_SOURCE, ESP_INTR_FLAG_IRAM, isr, this, &_isr_handle) != ESP_OK) {
      return false;  // the controller stays stopped
    }
  }

  // Write the configuration and start the controller
  xQueueReset(_rx_queue);
  portENTER_CRITICAL(&_spinlock);
  restart();
  portEXIT_CRITICAL(&_spinlock);
  return true;
}

//------------------------------------------------------------------------------
//   Configuration
//------------------------------------------------------------------------------

// Writes all configuration registers, with the given TX/RX error counters.
// Must be called in reset mode; exits reset mode at the end to start the
// controller.
void TWAI_Lite::configure(uint8_t tec, uint8_t rec) {
  // Extended register layout first: on the ESP32 the other registers are at
  // different addresses/bits in the basic layout. CLKOUT disabled.
  *reg(REG_CDR) = CDR_EXT_LAYOUT | CDR_CLKOUT_OFF;

  // Operating mode bits can only be written in reset mode: keep RM set here,
  // otherwise the controller would start before the error counters (only
  // writable in reset mode) are programmed.
  const uint32_t mode = modeBits();
  *reg(REG_MODE) = mode | MODE_RM;

  // Acceptance filter: accept everything (single filter mode, mask = don't care)
  for (uint8_t i = 0; i < 4; i++) {
    *reg(ACR(i)) = 0;
    *reg(AMR(i)) = 0xFF;
  }

  *reg(REG_BTR0) = _btr0;
  *reg(REG_BTR1) = _btr1;

  // Error counters and warning limit
  *reg(REG_EWL) = 96;
  *reg(REG_TEC) = tec;
  // Errata: in listen only mode the controller must not send dominant bits.
  // Setting REC to 128 forces it error passive; the counters stay frozen in
  // listen only mode (TWAI_ERRATA_FIX_LISTEN_ONLY_DOM)
  *reg(REG_REC) = _listen_only ? 128 : rec;

  // Interrupts: RX, TX, error, bus error (also clears the ESP32 brp_div bit)
  *reg(REG_INT_ENA) = INT_ENABLED;
  (void)*reg(REG_INT_RAW);  // clear any latched interrupts

  _bus_off = false;
  _recovering = false;

  // Start the controller (exit reset mode)
  *reg(REG_MODE) = mode;
  while (*reg(REG_MODE) & MODE_RM) {
    *reg(REG_MODE) = mode;
  }
  _running = true;  // controller is out of reset mode; the ISR TX path may run
}

// Take the controller off the bus (task context, lock held). A hardware reset,
// as entering reset mode while a frame is on the bus corrupts the next received
// frame on the ESP32. The in-flight frame is lost; restart() must follow.
void TWAI_Lite::stop() {
  TWAI_HW_RESET();
  *reg(REG_MODE) = MODE_RM;
  while (!(*reg(REG_MODE) & MODE_RM)) *reg(REG_MODE) = MODE_RM;
  _running = false;  // the ISR TX path must not touch the hardware
  _tx_pending = false;
}

// Start again after stop() (task context, lock held). Unsent frames are
// dropped: they are stale, and may have been meant for another bit rate.
void TWAI_Lite::restart() {
  xQueueReset(_tx_queue);
  configure(0, 0);
}

// Hardware reset of the TWAI peripheral. Needed by the invalid-RX-frame and
// RX-FIFO-corruption errata: the corrupted FIFO state can only be cleared by a
// hardware reset, not by rewriting the registers.
void TWAI_Lite::errataReset() {
#ifdef TWAI_LITE_ESP32_ERRATA
  // Decide whether to re-send the in-flight frame from the hardware TX buffer
  // status BEFORE entering reset mode, like ESP-IDF
  // (twai_hal_prepare_for_reset()): if the buffer is already free the frame
  // completed and must not be sent again. Worst case it completes right after
  // this check and is sent twice, exactly as in ESP-IDF.
  const bool retry_tx = _tx_pending && !(*reg(REG_STATUS) & STATUS_TBS);
  *reg(REG_MODE) = MODE_RM;  // enter reset mode (stops the controller)
  while (!(*reg(REG_MODE) & MODE_RM)) *reg(REG_MODE) = MODE_RM;
  // Preserve the error counters across the reset like ESP-IDF
  // (twai_ll_save_reg()/twai_ll_restore_reg()), so fault confinement
  // (error warning/passive/bus-off) keeps working while resets are frequent
  const uint8_t tec = *reg(REG_TEC) & 0xFF;
  const uint8_t rec = *reg(REG_REC) & 0xFF;
  TWAI_HW_RESET();           // resets the peripheral into reset mode
  configure(tec, rec);       // rewrite config and restart
  if (retry_tx) {
    // The in-flight frame was cancelled by the reset; send it again
    startTransfer(_tx_current);
    _tx_pending = true;
  } else {
    // Frame already completed (or nothing in flight): the buffer is empty
    _tx_pending = false;
  }
#endif
}

//------------------------------------------------------------------------------
//   Transmission
//------------------------------------------------------------------------------

bool TWAI_Lite::sendFrame(const TWAI_Lite_Frame& msg) {
  // Listen only mode cannot transmit (the TX buffer would never be released)
  if (_listen_only || _tx_queue == nullptr) return false;
  portENTER_CRITICAL(&_spinlock);
  bool ok;
  if (_running && !_tx_pending && uxQueueMessagesWaiting(_tx_queue) == 0) {
    // Hardware TX buffer is free, the controller is running and nothing is
    // queued ahead of this frame: transmit now
    startTransfer(msg);
    _tx_pending = true;
    ok = true;
  } else {
    // Paused, bus-off (the controller is in reset mode, where the TX buffer
    // addresses are the acceptance filter registers) or buffer busy: queue
    // it. The ISR hands it to the hardware when the buffer is free or
    // bus-off recovery completes. (Frames queued while paused are dropped.)
    ok = xQueueSend(_tx_queue, &msg, 0) == pdTRUE;
  }
  portEXIT_CRITICAL(&_spinlock);
  return ok;
}

void TWAI_Lite::startTransfer(const TWAI_Lite_Frame& f) {
  _tx_current = f;  // keep a copy in case an errata reset aborts the transfer
  const uint8_t dlc = (f.dlc > 8) ? 8 : f.dlc;
  const bool rtr = (f.flags & 0x02) != 0;

  *reg(REG_FRAME_INFO) = (f.ext ? FRAME_EFF : 0) | (rtr ? FRAME_RTR : 0) | dlc;
  if (f.ext) {  // Extended frame: 29 bit ID + data at 0x054
    const uint32_t id = f.id & EXT_ID_MASK;
    *reg(REG_ID_0) = (id >> 21) & 0xFF;
    *reg(REG_ID_1) = (id >> 13) & 0xFF;
    *reg(REG_ID_2) = (id >> 5) & 0xFF;
    *reg(REG_ID_3) = (id << 3) & 0xFF;
    if (!rtr) {
      for (uint8_t i = 0; i < dlc; i++) *reg(DATA_EFF(i)) = f.data[i];
    }
  } else {  // Standard frame: 11 bit ID + data at 0x04C
    const uint32_t id = f.id & STD_ID_MASK;
    *reg(REG_ID_0) = (id >> 3) & 0xFF;
    *reg(REG_ID_1) = (id << 5) & 0xFF;
    if (!rtr) {
      for (uint8_t i = 0; i < dlc; i++) *reg(DATA_SFF(i)) = f.data[i];
    }
  }
  // The transmit command must be written last so it is not overwritten
  *reg(REG_CMD) = CMD_TR;
}

bool TWAI_Lite::changeSpeed(const TWAI_Lite_Speed& new_speed) {
  uint32_t btr0, btr1;
  if (_isr_handle == nullptr || !calcTiming(new_speed.bitrate, btr0, btr1)) {
    return false;  // never started, or not achievable: keep the old speed
  }
  portENTER_CRITICAL(&_spinlock);
  _btr0 = btr0;
  _btr1 = btr1;
  if (!_paused) {  // (otherwise pause(false) applies the new timing)
    stop();
    restart();
  }
  portEXIT_CRITICAL(&_spinlock);
  return true;
}

void TWAI_Lite::pause(bool paused) {
  if (_isr_handle == nullptr) return;  // never started
  portENTER_CRITICAL(&_spinlock);
  if (paused != _paused) {
    _paused = paused;
    if (paused) {
      stop();
    } else {
      restart();
    }
  }
  portEXIT_CRITICAL(&_spinlock);
}

bool TWAI_Lite::recover() {
  portENTER_CRITICAL(&_spinlock);
  const bool start = _bus_off && !_recovering && !_paused;
  if (start) {
#ifdef TWAI_LITE_ESP32_ERRATA
    // Errata: recovery only completes once both TEC and REC reach 0, but
    // on the ESP32 the REC keeps counting while bus-off. Seen on hardware
    // (ESP32 rev 3.1, experiments/cantester): after a real bus-off REC sits
    // at 128 and recovery never completes, even after the ISR's TEC 0/255
    // re-trigger; re-triggering again here zeroes REC, but the controller
    // then transmits a stale frame while still bus-off, REC goes to 1 and
    // recovery stalls again. A peripheral reset + reconfigure (as the
    // errata resets do) recovers reliably. Note: this rejoins the bus at
    // once instead of after 128 x 11 recessive bits.
    // (TWAI_ERRATA_FIX_BUS_OFF_REC)
    TWAI_HW_RESET();  // resets the peripheral into reset mode
    configure(0, 0);  // clears _bus_off/_recovering, exits reset mode
    // The in-flight frame was lost with the bus-off: go on with the next one
    TWAI_Lite_Frame next;
    if (xQueueReceive(_tx_queue, &next, 0) == pdTRUE) {
      startTransfer(next);
      _tx_pending = true;
    }
    portEXIT_CRITICAL(&_spinlock);
    return true;
#else
    // Exiting reset mode starts the bus-off recovery sequence: the controller
    // waits for 128 occurrences of 11 recessive bits, then clears BS and
    // raises EI, where the ISR resumes transmission (like ESP-IDF's
    // twai_hal_start_bus_recovery())
    _recovering = true;
    *reg(REG_MODE) = modeBits();
#endif
  }
  portEXIT_CRITICAL(&_spinlock);
  return start;
}

//------------------------------------------------------------------------------
//   Reception
//------------------------------------------------------------------------------

bool TWAI_Lite::receiveFrame(TWAI_Lite_Frame& msg) {
  return xQueueReceive(_rx_queue, &msg, 0) == pdTRUE;
}

void TWAI_Lite::drainRxFifo(BaseType_t& woken, uint32_t max_frames) {
  while (max_frames-- > 0 && *reg(REG_RX_MSG_CNT) > 0) {
    const uint32_t status = *reg(REG_STATUS);
#ifdef CONFIG_IDF_TARGET_ESP32
    if (status & STATUS_DOS) {
      // Data overrun: frames that did not fit in the FIFO are still counted
      // by the RX message counter but hold no valid data, and they cannot be
      // told apart from valid ones. Like ESP-IDF
      // (twai_hal_clear_rx_fifo_overrun()), discard everything left in the
      // FIFO, then clear the overrun.
      _error_flags = _error_flags | ERR_RX_LOST;
      while (*reg(REG_RX_MSG_CNT) > 0) *reg(REG_CMD) = CMD_RRB;
      *reg(REG_CMD) = CMD_CDO;
      break;
    }
#else
    if (status & STATUS_MS) {
      // ESP32S3: this particular FIFO entry is an overrun frame with no valid
      // data. Release it and carry on with the next one (as ESP-IDF).
      _error_flags = _error_flags | ERR_RX_LOST;
      *reg(REG_CMD) = CMD_RRB;
      // Clear the (latched) data overrun status once the FIFO is empty
      if (*reg(REG_RX_MSG_CNT) == 0) *reg(REG_CMD) = CMD_CDO;
      continue;
    }
#endif
    TWAI_Lite_Frame f = {};  // zeroed: consumers may look at the data past the DLC
    // Valid frames decrement the REC
#ifdef TWAI_LITE_ESP32_ERRATA
    _rec_sw = (_rec_sw > 0) ? (uint8_t)(_rec_sw - 1) : 0;
#endif
    const uint32_t info = *reg(REG_FRAME_INFO);
    const bool ext = (info & FRAME_EFF) != 0;
    const bool rtr = (info & FRAME_RTR) != 0;
    f.ext = ext;
    f.dlc = (info & 0x0F) > 8 ? 8 : (info & 0x0F);
    if (rtr) f.flags = 0x02;
    const uint8_t len = rtr ? 0 : f.dlc;  // RTR frames carry no data
    if (ext) {  // Extended frame: 29 bit ID (reads masked to the 8-bit HW field)
      f.id = ((*reg(REG_ID_0) & 0xFF) << 21) | ((*reg(REG_ID_1) & 0xFF) << 13) |
             ((*reg(REG_ID_2) & 0xFF) << 5) | ((*reg(REG_ID_3) & 0xFF) >> 3);
      for (uint8_t i = 0; i < len; i++) f.data[i] = *reg(DATA_EFF(i));
    } else {  // Standard frame: 11 bit ID
      f.id = ((*reg(REG_ID_0) & 0xFF) << 3) | ((*reg(REG_ID_1) & 0xFF) >> 5);
      for (uint8_t i = 0; i < len; i++) f.data[i] = *reg(DATA_SFF(i));
    }
    *reg(REG_CMD) = CMD_RRB;  // release the buffer (rotates the FIFO)
    if (xQueueSendFromISR(_rx_queue, &f, &woken) != pdTRUE) {
      _error_flags = _error_flags | ERR_RX_LOST;
    }
  }
}

//------------------------------------------------------------------------------
//   Interrupt handler
//------------------------------------------------------------------------------

void TWAI_Lite::isr(void* arg) {
  static_cast<TWAI_Lite*>(arg)->handleInterrupt();
}

// ISR: load the next queued frame into the (free) hardware TX buffer
void TWAI_Lite::startNextFromIsr(BaseType_t& woken) {
  TWAI_Lite_Frame next;
  if (xQueueReceiveFromISR(_tx_queue, &next, &woken) == pdTRUE) {
    startTransfer(next);
    _tx_pending = true;
  }
}

void TWAI_Lite::handleInterrupt() {
  portENTER_CRITICAL_ISR(&_spinlock);
  BaseType_t woken = pdFALSE;

  // Reading the interrupt register clears the latched interrupts (except RI).
  // Snapshot the status together with it (like twai_hal_decode_interrupt()),
  // so that the TX and error decisions below are based on the state that
  // matches these interrupts, not on a later one (after the RX drain or an
  // errata reset).
  const uint32_t intr = *reg(REG_INT_RAW);
  const uint32_t status = *reg(REG_STATUS);
#ifdef TWAI_LITE_ESP32_ERRATA
  // Errata: only drain the frames already received when the interrupt was
  // read. A frame completing while the drain runs may be the invalid frame
  // following a bus error that this pass has not seen; RI stays set, so the
  // next pass handles it after checking for that error.
  const uint32_t rx_max = *reg(REG_RX_MSG_CNT);
#else
  const uint32_t rx_max = UINT32_MAX;
#endif

  bool reset_periph = false;
  // A transfer started in this pass: the TBS bit in the status snapshot
  // predates it, so it must not be taken as that frame's completion
  bool tx_started = false;

  const uint32_t ecc = (intr & INT_BEI) ? *reg(REG_ECC) : 0;  // reading ECC rearms the bus error interrupt
#ifdef TWAI_LITE_ESP32_ERRATA
  // Errata: hardware REC, read AFTER ECC: any RX error before the ECC read
  // is counted here, any later one raises a new bus error interrupt
  const uint8_t rec = *reg(REG_REC) & 0xFF;
  const bool rec_rose = rec > _rec_isr;
  _rec_isr = rec;
#endif

  if (intr & INT_BEI) {
    _last_ecc = ecc & 0xFF;              // diagnostics: type/dir/segment
#ifdef TWAI_LITE_ESP32_ERRATA
    // Software REC mirror: the errata resets below zero the hardware REC
    if (ecc & ECC_DIR_RX) {
      _rec_sw = (_rec_sw > 247) ? 255 : (uint8_t)(_rec_sw + 8);
      // Latch errors if we exceed the error warning level
      if (_rec_sw >= 96) _error_flags = _error_flags | ERR_RX_EWL;
    }

    // Errata: invalid RX frame. If a bus error occurred in the data or CRC
    // field of a received frame, the data of the next received frame can be
    // invalid. Reset the peripheral to clear the corrupted state
    // (TWAI_ERRATA_FIX_RX_FRAME_INVALID)
    //
    // ESP-IDF only resets for RX errors in the data / CRC sequence / ACK
    // delimiter segments. That is not enough when the ISR is delayed: ECC
    // only captures the FIRST bus error until it is read, so an earlier
    // harmless error (e.g. in the ID, or a CRC error) can hide a later data
    // field error, and the corrupted frame that follows it would be
    // delivered (seen on hardware with the ISR held off for 0.2-5 ms). Reset
    // on every RX error instead: this normally finds the FIFO empty (the
    // ISR drains each frame as it arrives), so it only costs frames that
    // were still waiting in the FIFO, and only when there are bus errors.
    // A TX error can mask an RX error too, but every RX error raises the
    // REC (unless a valid frame lowered it again, and that frame is then
    // still in the FIFO), so also reset if REC rose or frames are waiting.
    // Not resetting on a lone TX error matters on a bus with no other node:
    // every retransmission gets an ACK error.
    if ((ecc & ECC_DIR_RX) || rec_rose || *reg(REG_RX_MSG_CNT) > 0) {
      reset_periph = true;
    }
#endif
  }

#ifdef TWAI_LITE_ESP32_ERRATA
  // Errata: RX FIFO corruption. Once the RX message counter maxes out at 64 the
  // FIFO is unrecoverable; reset at 62 like ESP-IDF
  // (TWAI_ERRATA_FIX_RX_FIFO_CORRUPT)
  if ((intr & INT_RI) && *reg(REG_RX_MSG_CNT) >= RX_FIFO_CORRUPT_THRESH) {
    reset_periph = true;
  }
#endif

  //--- Errors / bus-off: latch persistent conditions only — error warning
  //--- level (ES, TEC/REC >= 96) or bus-off (BS) — like MCP2515_Lite's EFLG
  //--- (EWARN|TXBO) check and the ESP-IDF ABOVE_ERR_WARN / BUS_OFF alerts.
  //--- EI also fires on the transition back below EWL, which must not latch.
  if ((intr & INT_EI) && (status & STATUS_ES)) _error_flags = _error_flags | ERR_EWL;
  if ((status & STATUS_BS) && !_bus_off) {
    // Entered bus-off: the controller has put itself into reset mode and the
    // in-flight frame is lost. Stop the TX path (in reset mode the TX buffer
    // addresses are the acceptance filter registers) until recover().
    _error_flags = _error_flags | ERR_BUS_OFF;
    _bus_off = true;
    _recovering = false;
    _running = false;
    _tx_pending = false;
#ifdef TWAI_LITE_ESP32_ERRATA
    // Errata: bus-off recovery requires both TEC and REC to reach 0, but the
    // REC can be left non-zero if errors keep arriving before the ISR
    // responds. Re-triggering the bus-off (TEC 0 then 255) forces REC to 0
    // (TWAI_ERRATA_FIX_BUS_OFF_REC)
    *reg(REG_TEC) = 0;
    *reg(REG_TEC) = 255;
    (void)*reg(REG_INT_RAW);  // clear the re-triggered bus-off interrupt
#endif
  } else if ((intr & INT_EI) && !(status & STATUS_BS) && _recovering) {
    // Bus-off recovery complete: error active again, resume transmitting
    // the frames queued meanwhile
    _bus_off = false;
    _recovering = false;
    _running = true;
    startNextFromIsr(woken);
    tx_started = _tx_pending;
  }

  if (!_bus_off) {
    if (reset_periph) {
      // An errata peripheral reset is a significant event (pending frames are
      // lost) but it is NOT a persistent bus-error state, so it does not set
      // an error flag; count it for diagnostics instead (ESP-IDF reports it as
      // the separate TWAI_ALERT_PERIPH_RESET).
      _periph_reset_count = _periph_reset_count + 1;
      // The reset invalidates all pending RX frames and cancelled any
      // in-flight TX; errataReset() already re-sent a frame that was
      // mid-flight (then _tx_pending is true). If no frame is in flight now,
      // a TX may have completed just before the reset (its latched interrupt
      // was consumed by the INT_RAW read above) or frames are simply queued —
      // advance the TX pipeline (ESP-IDF likewise still processes its TX
      // buffer free event after a peripheral reset).
      errataReset();
      if (!_tx_pending) startNextFromIsr(woken);
    } else {
      //--- Receive: drain the hardware FIFO into the RX queue
      if (intr & INT_RI) {
        drainRxFifo(woken, rx_max);
      }

      //--- Transmit complete. The TX buffer status in the snapshot is the
      //--- authority, as in ESP-IDF: TI alone is not enough, it may be a
      //--- stale interrupt for a frame whose completion was already handled
      //--- (while the next frame is still on the bus), and on the ESP32 the
      //--- TI itself can be lost when read on the same APB cycle as it is set
      //--- (TWAI_ERRATA_FIX_TX_INTR_LOST), so a pending frame with the buffer
      //--- free counts as completed. Gated on _running so a stale TI latched
      //--- while paused cannot touch the hardware buffer.
      const bool tx_done = status & STATUS_TBS;
      if (_running && _tx_pending && tx_done && !tx_started) {
        _tx_pending = false;
        startNextFromIsr(woken);
      }
    }
  }

  portEXIT_CRITICAL_ISR(&_spinlock);
  if (woken == pdTRUE) {
    portYIELD_FROM_ISR();
  }
}
