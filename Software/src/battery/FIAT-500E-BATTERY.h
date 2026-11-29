#ifndef FIAT_500E_BATTERY_H
#define FIAT_500E_BATTERY_H

#include "UdsCanBattery.h"

#ifndef SMALL_FLASH_DEVICE

// Fiat 500e (2020+, "500BEV", 42 kWh) battery pack with its internal BPCM (TC275, 108s NMC).
// The BPCM switches the pack's own main contactors; this integration plays the vehicle side of
// the EVCU <-> BPCM interface on the vehicle CAN bus (500 kbit/s) and reads values over UDS.
// See FIAT-500E-BATTERY.cpp for the protocol, how it was derived and the hardware requirements.
class Fiat500eBattery : public UdsCanBattery {
 public:
  // Use this constructor for the second battery.
  Fiat500eBattery(DATALAYER_BATTERY_TYPE* datalayer_ptr, CAN_Interface targetCan) : UdsCanBattery(targetCan) {
    datalayer_battery = datalayer_ptr;
    dtc = &datalayer_battery->dtc;
  }

  // Use the default constructor to create the first or single battery.
  Fiat500eBattery() : UdsCanBattery() {
    datalayer_battery = &datalayer.battery;
    dtc = &datalayer_battery->dtc;
  }
  virtual void setup(void);
  virtual void handle_incoming_can_frame(CAN_frame rx_frame);
  virtual void update_values();
  virtual void transmit_can(unsigned long currentMillis);
  static constexpr const char* Name = "Fiat 500e 2020+ 42kWh";

  String get_uds_info_html() override;

  // Writes DID 0xA004 "Enable HV Battery Contactors" = 0xFF (extended session, no security
  // access). This is the service step run after a pack replacement. A pack removed from a vehicle
  // stores 0x00 there and will then never close its contactors. This runs automatically, once per
  // boot, the first time A004 is read as anything other than 0xFF. Calling this starts it again.
  void request_enable_contactors();

 protected:
  uint16_t handle_pid(uint16_t pid, uint32_t value, const uint8_t* data, uint16_t length) override;
  void on_uds_sequence_step(uint16_t state, uint8_t sid, const uint8_t* data, uint16_t len) override;
  void on_uds_sequence_timeout(uint16_t state) override;

 private:
  DATALAYER_BATTERY_TYPE* datalayer_battery;

  enum : uint16_t {
    STATE_ENABLE_SESSION = 1,  // 10 03
    STATE_ENABLE_WRITE,        // 2E A0 04 FF
    STATE_ENABLE_DEFAULT,      // 10 01, back to the default session
  };

  // Progress of the A004 write (see request_enable_contactors()).
  enum class EnableWrite : uint8_t {
    NotNeeded,  // not attempted (A004 not read yet, or read as 0xFF)
    Pending,    // queued or in progress
    Done,       // positive response to 2E
    Rejected,   // negative response to 10 03 or 2E, see enable_write_nrc
    TimedOut,   // no response to 10 03 or 2E
  };
  EnableWrite enable_write = EnableWrite::NotNeeded;
  bool enable_write_attempted = false;  // the automatic write only runs once per boot
  uint8_t enable_write_sid = 0;         // request SID that failed (0x10 / 0x2E)
  uint8_t enable_write_nrc = 0;

  static uint8_t crc8_j1850(const uint8_t* data, uint8_t len);  // poly 0x1D, init 0xFF, xorout 0xFF
  void send_e2e_frame(CAN_frame& frame, uint8_t counter_byte, uint8_t crc_byte);

  static const int NUMBER_OF_CELLS = 108;
  static const int MAX_CELL_VOLTAGE_MV = 4250;  // BPCM cell limits (DID A026)
  static const int MIN_CELL_VOLTAGE_MV = 2800;
  static const int MAX_PACK_VOLTAGE_DV = 4590;  // 108 x 4.25 V
  static const int MIN_PACK_VOLTAGE_DV = 3024;  // 108 x 2.80 V
  static const int MAX_CELL_DEVIATION_MV = 150;

  // UDS DIDs (ReadDataByIdentifier, default session; requests on 0x7E7, responses on 0x7EF).
  static const uint16_t DID_SOC = 0xA010;               // 6 x u8, 0.4 %/bit; byte 0 = coulomb-counted SOC
  static const uint16_t DID_CURRENT = 0xA00A;           // 2 x u16, (raw - 0x8000) x 0.05 A, + = charge
  static const uint16_t DID_VOLTAGES = 0xA011;          // u16 [0] = pack voltage, 0.1 V/bit (sum of cells)
  static const uint16_t DID_CELL_MINMAX = 0xA009;       // [2..3] max cell mV, [4..5] min cell mV
  static const uint16_t DID_LIMITS = 0xA020;            // 3 x charge + 3 x discharge current limit, 0.01 A
  static const uint16_t DID_TEMPS = 0xA200;             // u8 x 24, deg C + 40; [0..9] = module sensors
  static const uint16_t DID_CONTACTOR_ENABLE = 0xA004;  // 0xFF = enabled, 0x00 = disabled (spare pack)
  static const uint16_t DID_BALANCING = 0xA070;         // 29 bytes; [26] = number of cells with a balance request
  static const uint16_t DID_ISOLATION = 0xA016;         // 6 x u16 kOhm: [0..5] contactors closed, [6..11] open;
                                                        // each HV+ side, HV- side, total; 4194 = not measured
  static const uint16_t ISOLATION_NOT_MEASURED = 4194;
  static const uint16_t DID_CELLS_FIRST = 0xA100;  // A100..A108: 12 x u16 cell mV each (9 AFEs)
  static const uint16_t DID_CELLS_LAST = 0xA108;

  uint8_t soc_raw = 0xFF;  // 0xFF = not read yet
  uint16_t current_raw = 0x8000;
  uint16_t pack_voltage_dV = 0;
  uint16_t cell_max_mV = 0;
  uint16_t cell_min_mV = 0;
  uint16_t charge_limit_cA = 0;     // smallest of the three charge limits, 0.01 A
  uint16_t discharge_limit_cA = 0;  // smallest of the three discharge limits, 0.01 A
  bool limits_valid = false;
  int16_t temp_min_C = 0;
  int16_t temp_max_C = 0;
  bool temps_valid = false;
  uint8_t contactor_enable = 0x01;  // DID A004, 0x01 = not read yet
  bool contactor_enable_read = false;

  uint8_t balancing_cells = 0;  // DID A070 [26]
  // DID A016, kOhm. Index 0 = HV+ side, 1 = HV- side, 2 = total. Index [0] = contactors closed,
  // [1] = contactors open.
  uint16_t iso_kohm[2][3] = {};
  bool iso_valid[2] = {false, false};
  uint16_t iso_min_kohm[2] = {0xFFFF, 0xFFFF};  // lowest total seen in each state
  bool balancing_cells_read = false;

  // Broadcast values (0x220 cell voltages, 0x2C4 balancing status)
  uint16_t bc_cell_avg_mV = 0, bc_cell_max_mV = 0, bc_cell_min_mV = 0;
  uint8_t bc_balancing_status = 0;  // 0x2C4 byte 7: 0x01 = idle, 0x04 = balancing (only values seen)
  bool bc_balancing_status_read = false;
  uint8_t bc_contactor_state = 0;  // 0x150 byte 5 bits 1:0: 0 = open, 1 = precharging, 2 = closed
  bool bc_contactor_state_read = false;

  uint8_t e2e_counter = 0;
  unsigned long previousMillis20 = 0;

  // Vehicle (EVCU) frames the BPCM requires. All three carry a 4-bit rolling counter in the high
  // nibble of the byte before the CRC and a CRC-8 SAE J1850 over the preceding bytes.
  //  0x0B4 (DLC 7): byte 1 bit 2 = HV request, byte 2 bits 7:5 = power mode (3 = run).
  //  0x108: no content needed (zeros).
  //  0x1D8: byte 4 bits 7:5 = contactor request: 1 = close, 0 = open, 2 = emergency open.
  CAN_frame F5_0B4 = {.FD = false, .ext_ID = false, .DLC = 7, .ID = 0x0B4, .data = {0x00, 0x04, 0x60, 0, 0, 0, 0}};
  CAN_frame F5_108 = {.FD = false, .ext_ID = false, .DLC = 8, .ID = 0x108, .data = {0, 0, 0, 0, 0, 0, 0, 0}};
  CAN_frame F5_1D8 = {.FD = false, .ext_ID = false, .DLC = 8, .ID = 0x1D8, .data = {0, 0, 0, 0, 0x00, 0, 0, 0}};
};

#endif  // SMALL_FLASH_DEVICE

#endif
