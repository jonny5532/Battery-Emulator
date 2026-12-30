#pragma once

#include "../datalayer/datalayer.h"
#include "UdsCanBattery.h"

class MgGen1Battery : public UdsCanBattery {
 public:
  // Use this constructor for the second battery.
  MgGen1Battery(DATALAYER_BATTERY_TYPE* datalayer_ptr, CAN_Interface targetCan, bool* allowed_contactor_closing_ptr);
  // Use the default constructor to create the first or single battery.
  MgGen1Battery();

  virtual void setup(void);
  virtual void handle_incoming_can_frame(CAN_frame rx_frame);
  virtual uint16_t handle_pid(uint16_t pid, uint32_t value, const uint8_t* data, uint16_t length);
  virtual void update_values();
  virtual void transmit_can(unsigned long currentMillis);
  virtual void got_battery_type(uint32_t type);
  virtual void reset_BMS() override;
  virtual bool supports_reset_BMS() override;
  virtual void on_uds_sequence_step(uint16_t state, uint8_t sid, const uint8_t* data, uint16_t len) override;

  static constexpr const char* Name = "MG Gen1 (HS/ZS/MG5/MarvelR)";

  // Decodes the continuous limits from a 0x172 payload. False if invalid.
  static bool decode_bms_limits(const uint8_t* data, int32_t* discharge_W, int32_t* charge_W);

  String get_uds_info_html() override;
  const char* get_dtc_json_filename() override { return "mg_dtc.json"; }

  // EXPERIMENTAL balancing via the "reset loop" (see
  // experiments/mg5/emu/docs/balancing_strategy.md). Start/Stop buttons appear
  // on the advanced battery page.
  bool supports_balancing_request() override { return true; }
  void initiate_balancing() override;
  void end_balancing() override;
  bool is_balancing_active() override;

 private:
  DATALAYER_BATTERY_TYPE* datalayer_battery;

  void announce_contactor_state(bool state);

  // ---- Balancing reset loop (MG-GEN1-BALANCING.cpp) ----

  // Phases of the reset loop. Terminal phases (IDLE, STOPPED, FAILED, ERROR)
  // release all holds so normal operation resumes.
  enum BalPhase : uint8_t {
    BAL_IDLE = 0,
    BAL_OPENING,          // Holding contactors open, waiting for the BMU to report them open
    BAL_HEADSTART_RESET,  // Doing the first reset (R0), T0 = R0 + 5 s
    BAL_HEADSTART_WAIT,   // First boot running, reset again at R0 + 100 s
    BAL_LOOP_RESET,       // Doing a loop reset
    BAL_LOOP_WAIT,        // Loop boot running, reset again before R + 110 s
    BAL_FINAL_RESET,      // Doing the final reset (clock >= T0 + 1800 s)
    BAL_FINAL_HOLD,       // Final boot: contactors held open while the BMU evaluates the cells
    BAL_CLOSING,          // Hold released, waiting for the contactors to close
    BAL_CONFIRMING,       // Closed, waiting for 0x293 to show cells selected
    BAL_BALANCING,        // 0x293 says balancing is running; power released
    BAL_STOPPED,          // Stopped by the user
    BAL_FAILED,           // Closed but balancing never showed up
    BAL_ERROR,            // Gave up (UDS failures, no contactor feedback, ...)
    BAL_COMPLETED,        // The BMU ended the session normally (0x293 byte 2 bit 2)
    BAL_LEVEL,            // Rested, and the BMU's own cell SOCs say there's nothing to balance (never closed)
    BAL_ABORTED,          // Balancing ended without the completed bit (new fault, contactors opened, ...)
  };
  // What a reset sequence is for.
  enum BalResetKind : uint8_t { BAL_KIND_HEADSTART, BAL_KIND_LOOP, BAL_KIND_FINAL };

  void balancing_tick(unsigned long now);
  void bal_set_phase(BalPhase phase, const char* why);
  void bal_log(const char* fmt, ...);
  bool bal_phase_active() const;
  bool bal_holds_contactors_open() const;
  bool bal_holds_power_zero() const;
  void bal_begin_reset(BalResetKind kind);
  void bal_on_step(uint16_t state, uint8_t sid, const uint8_t* data, uint16_t len);
  void bal_on_timeout(uint16_t state);
  void bal_step_failed(uint16_t state, const char* why);
  void bal_after_clock_read(unsigned long now);
  void bal_after_reset_reply(unsigned long now, bool confirmed_by_reply);
  void bal_schedule_next_loop_reset();
  uint32_t bal_required_rest_s(unsigned long now, int16_t* temp_dC) const;
  void bal_update_required_rest(unsigned long now);
  bool bal_rest_depends_on_temp() const;
  bool bal_send_after_b064(uint16_t failed_state);
  bool bal_send_pre_clock(uint16_t failed_state);
  bool bal_send_post_b064(uint16_t failed_state);
  void bal_handle_rest_counter(uint16_t state, const uint8_t* data, uint16_t len, unsigned long now);
  void bal_anchor_T0(uint32_t clock, const char* when);
  void bal_check_rest_after_boot();
  void bal_check_level();
  void bal_probe_failed(unsigned long now);
  bool bal_rest_lost(uint32_t from_s, uint32_t to_s, const char* when);
  uint32_t bal_final_rest_s() const { return bal_R > bal_T0 ? bal_R - bal_T0 : 0; }
  void bal_record_try(unsigned long now, uint8_t cells);
  uint32_t bal_run_limit_s() const;
  void bal_rest_needed_html(String& s);
  void bal_track_bmu_frame(unsigned long now);
  void bal_handle_0x293(const CAN_frame& rx_frame);
  void bal_handle_0x297(const CAN_frame& rx_frame);
  String bal_get_html();
  void on_uds_sequence_timeout(uint16_t state) override;

  // Requests from the web task, picked up by balancing_tick().
  volatile bool bal_start_requested = false;
  volatile bool bal_stop_requested = false;

  BalPhase bal_phase = BAL_IDLE;
  BalResetKind bal_reset_kind = BAL_KIND_HEADSTART;
  unsigned long bal_phase_since_ms = 0;
  unsigned long bal_started_ms = 0;
  unsigned long bal_last_tick_ms = 0;
  char bal_status[96] = "Not started";

  // Clock values are BMU RTC seconds since 2000-01-01 (0 = unknown).
  uint32_t bal_T0 = 0;  // Both stamps (0x9435, 0x9343) are at or before this
  // Rest the BMU needs at the final boot (s): 1800 for MG5 NMC; temperature-dependent for LFP and the ZS.
  // Re-evaluated at each reset, so a pack that cools past a threshold just loops for longer.
  uint32_t bal_rest_required_s = 1800;
  int16_t bal_rest_temp_dC = INT16_MIN;  // Temperature it was chosen for (INT16_MIN = unknown)
  unsigned long bal_temps_valid_ms = 0;  // When 0x2A2 last carried a valid min and max
  uint32_t bal_R = 0;                    // Clock read just before the last 11 01
  unsigned long bal_R_ms = 0;            // millis() when that clock reply arrived
  uint32_t bal_last_clock = 0;           // Most recent clock reading (any)
  unsigned long bal_last_clock_ms = 0;
  uint32_t bal_seq_clock = 0;  // Clock read within the current reset sequence
  unsigned long bal_seq_clock_ms = 0;
  unsigned long bal_next_reset_ms = 0;    // When the next reset is due (0 = none scheduled)
  unsigned long bal_reset_sent_ms = 0;    // When 11 01 was sent
  unsigned long bal_reset_reply_ms = 0;   // When 51 01 arrived (or the reset was inferred)
  unsigned long bal_postboot_due_ms = 0;  // When to read clock/B064 in the new boot (0 = done)
  unsigned long bal_retry_at_ms = 0;      // Back-off after a failed step
  bool bal_seq_running = false;
  unsigned long bal_seq_started_ms = 0;
  bool bal_deadline_warned = false;
  BalResetKind bal_boot_kind = BAL_KIND_HEADSTART;  // What the current boot was started as
  uint8_t bal_consecutive_failures = 0;
  uint16_t bal_boot_count = 0;     // Resets done in this run
  uint16_t bal_restart_count = 0;  // Times T0 had to be moved (late reset, clock jump)
  uint8_t bal_recovery_attempts = 0;

  // Brief closes ("probes") that ask the BMU whether it has rested enough.
  uint8_t bal_probe_count = 0;        // Probes that showed 0 cells
  uint32_t bal_rest_floor_s = 0;      // After a failed probe: don't try again before this much rest
  bool bal_closed_this_boot = false;  // Contactors closed since the last reset
  uint8_t bal_293_since_close = 0;    // 0x293 frames since the close
  uint32_t bal_last_close_ms = 0;     // How long the last failed probe kept the contactors closed
  uint32_t bal_b064_postboot = 0;     // 0xB064 running time read early in the current boot
  uint32_t bal_b064_prereset = 0;     // 0xB064 read just before the last reset
  uint32_t bal_postboot_clock = 0;

  // The BMU's own rest counter (DID 0xB0E4 bytes 0-3: rest at boot + uptime, in seconds). Only the
  // ZS firmware is known to have it, and the same DID means something else on the MG5, so it is used
  // only once two reads within one boot have shown it counting seconds.
  enum BalRestDid : uint8_t { BAL_RESTDID_UNKNOWN, BAL_RESTDID_COUNTS, BAL_RESTDID_UNUSABLE };
  BalRestDid bal_restdid = BAL_RESTDID_UNKNOWN;
  uint32_t bal_restdid_s = 0;             // Last value read
  unsigned long bal_restdid_ms = 0;       // When it was read (0 = not yet)
  uint32_t bal_restdid_boot_s = 0;        // Value read early in the current boot...
  unsigned long bal_restdid_boot_ms = 0;  // ...and when (0 = not read in this boot)
  bool bal_restdid_fresh = false;         // Read within the current UDS sequence
  uint32_t bal_restdid_prereset_s = 0;    // Value just before the last reset (0 = not read)
  // Bytes 4 and 5 of the same DID: highest and lowest cell SOC (%). Both the ZS and the MG5 have these.
  bool bal_did_absent = false;  // Refused, unanswered or malformed: stop reading it
  uint8_t bal_soc_max = 0xFF;   // 0xFF = unknown
  uint8_t bal_soc_min = 0xFF;
  uint8_t bal_rest_lost_count = 0;   // Times the rest rolled back in this run
  uint8_t bal_probe_lost_count = 0;  // ...of which straight after a failed probe
  uint32_t bal_probe_check_s = 0;    // Rest a failed probe started from, to compare after the reset (0 = none)

  // BMU frame liveness, to see the silence after each reset.
  unsigned long bal_last_bmu_frame_ms = 0;
  unsigned long bal_frames_back_ms = 0;  // When frames reappeared after a gap
  uint32_t bal_last_gap_ms = 0;          // Length of that gap
  bool bal_gap_since_reset = false;      // A gap was seen since the last 11 01

  // Decoded BMU status (0x297 / 0x293), for the diagnostics and the state machine.
  uint8_t bal_hv_state = 0xFF;          // 0x297 byte 1 bits 0-4
  uint8_t bal_contactor_status = 0xFF;  // 0x297 byte 6 bits 5-6
  uint8_t bal_fault_level = 0xFF;       // 0x297 byte 0 bits 1-3
  uint8_t bal_warning = 0xFF;           // 0x297 byte 2 bits 4-7
  bool bal_hvil_ok = false;             // 0x297 byte 6 bit 7
  unsigned long bal_last_297_ms = 0;
  uint8_t bal_293_raw[8] = {0};
  bool bal_293_seen = false;
  // 0x293: byte 1 = cells still selected (0 = not balancing). Byte 3 bit 0 = active on the firmwares
  // we have, but a ZS 44 kWh NMC pack sets it whenever the contactors are closed, so it isn't used.
  // byte 2 bit 2 = session completed normally (set ~0.1 s before byte 1 drops to 0 at the 8 h end).
  bool bal_balancing_flag = false;     // byte 1 != 0
  uint8_t bal_cells_selected = 0;      // byte 1
  uint8_t bal_cells_at_start = 0;      // byte 1 when balancing first showed up in this run
  bool bal_completed_bit = false;      // byte 2 bit 2, live
  bool bal_completed_latched = false;  // byte 2 bit 2 seen since balancing started in this run
  unsigned long bal_balancing_since_ms = 0;
  unsigned long bal_flag_changed_ms = 0;
  unsigned long bal_closed_ms = 0;  // When HV state 3 was first seen in this attempt
  unsigned long bal_open_ok_since_ms = 0;

  // Every close in this run and what the BMU made of it. Kept until the next start.
  struct BalTry {
    uint32_t rest_s;     // Rest at the boot
    uint32_t closed_ms;  // How long the contactors were closed for before the decision
    uint32_t run_s;      // Time since Start
    int16_t temp_dC;     // Pack temperature (INT16_MIN = unknown)
    uint8_t cells;       // Cells selected (0 = no balancing)
  };
  static const uint8_t BAL_MAX_TRIES = 8;
  BalTry bal_tries[BAL_MAX_TRIES] = {};
  uint8_t bal_try_count = 0;

  // History of the boots in this run.
  struct BalBoot {
    uint16_t n;
    uint8_t kind;
    uint32_t R;          // Clock just before 11 01
    uint32_t b064_pre;   // 0xB064 before the reset
    uint32_t b064_post;  // 0xB064 early in the new boot
    uint32_t gap_ms;     // BMU silence after the reset
    uint32_t lived_ms;   // How long the previous boot ran (R_ms - previous R_ms)
  };
  static const uint8_t BAL_BOOT_HISTORY = 10;
  BalBoot bal_boots[BAL_BOOT_HISTORY] = {};
  uint8_t bal_boot_head = 0;  // Next slot to write

  // Ring of recent log lines, newest last.
  static const uint8_t BAL_LOG_LINES = 30;
  static const uint8_t BAL_LOG_LEN = 100;
  struct BalLogLine {
    unsigned long ms;
    char text[BAL_LOG_LEN];
  };
  BalLogLine bal_log_lines[BAL_LOG_LINES] = {};
  uint8_t bal_log_head = 0;
  uint8_t bal_log_count = 0;

  static const uint16_t MAX_CELL_VOLTAGE_NMC_MV =
      4250;  // Trip: battery is put into emergency stop if one cell goes over this value
  static const uint16_t MIN_CELL_VOLTAGE_NMC_MV =
      2650;  // Trip: battery is put into emergency stop if one cell goes below this value
  static const uint16_t MAX_CELL_VOLTAGE_LFP_MV = 3650;
  static const uint16_t MIN_CELL_VOLTAGE_LFP_MV = 2650;

  // UDS PIDs
  static const uint16_t POLL_BATTERY_SOH = 0xB061;
  static const uint16_t POLL_BATTERY_NSTC_SERIAL = 0xB18C;
  static const uint16_t POLL_BATTERY_ECU_HW_NUMBER = 0xF18A;
  static const uint16_t POLL_BATTERY_VIN = 0xF190;
  static const uint16_t POLL_BATTERY_MFR_DATE = 0xF18B;
  static const uint16_t POLL_BATTERY_FINGERPRINT = 0xF183;
  static const uint16_t POLL_BATTERY_VEHICLE_HW_NUMBER = 0xF191;
  static const uint16_t POLL_BATTERY_SYSTEM_HW_NUMBER = 0xF192;
  static const uint16_t POLL_BATTERY_SYSTEM_SW_NUMBER = 0xF194;

  // PIDs read at boot time only (battery identifiers)
  static constexpr uint16_t UDS_BOOT_PID_LIST[] = {POLL_BATTERY_NSTC_SERIAL,
                                                   POLL_BATTERY_ECU_HW_NUMBER,
                                                   0xF120,
                                                   POLL_BATTERY_VEHICLE_HW_NUMBER,
                                                   POLL_BATTERY_FINGERPRINT,
                                                   POLL_BATTERY_MFR_DATE,
                                                   POLL_BATTERY_VIN,
                                                   POLL_BATTERY_SYSTEM_HW_NUMBER,
                                                   POLL_BATTERY_SYSTEM_SW_NUMBER,
                                                   0xF1A2,
                                                   0xF1AA};
  // PIDs read regularly
  static constexpr uint16_t UDS_STEADY_PID_LIST[] = {POLL_BATTERY_SOH};

  // Pack identifier: NSTC bytes 3-6 (0-indexed [2]-[5]) as big-endian uint32.
  static const uint32_t BATTERY_TYPE_MG_HS_PHEV = 0x46504544;    // "FPED" (0AFPED30)
  static const uint32_t BATTERY_TYPE_MG_ZS_44_NMC = 0x4C50454C;  // "LPEL" (05LPEL10)
  static const uint32_t BATTERY_TYPE_MG5_50_LFP = 0x3650424B;    // "6PBK" (066PBK40)
  static const uint32_t BATTERY_TYPE_MG5_52_NMC = 0x36504544;    // "6PED" (066PED90)
  static const uint32_t BATTERY_TYPE_MG5_61_NMC = 0x4C504550;    // "LPEP" (05LPEP2C)
  static const uint32_t BATTERY_TYPE_MG5_69_NMC = 0x4C50454E;    // "LPEN" (05LPEN2C / 05LPEN10)

  uint32_t batteryType = 0;

  // Identifier PID payloads
  uint8_t pid_ecu_hw_number[8] = {0};
  uint8_t pid_f120[16] = {0};
  uint8_t pid_nstc_serial[24] = {0};
  uint8_t pid_fingerprint[10] = {0};
  uint8_t pid_mfr_date[3] = {0};
  uint8_t pid_vin[17] = {0};
  uint8_t pid_vehicle_hw_number[5] = {0};
  uint8_t pid_system_hw_number[10] = {0};
  uint8_t pid_system_sw_number[10] = {0};
  uint8_t pid_f1a2[8] = {0};
  uint8_t pid_f1aa[5] = {0};

  // Contactor control. allowed_contactor_closing is an input from the
  // multi-battery controller; null means we're the primary battery, so we
  // always can close, otherwise we wait for this to be true.
  bool* allowed_contactor_closing = nullptr;
  bool announcedContactorsClosed = false;
  bool contactorCloseReset = false;
  uint8_t eightAcycle = 0;
  uint16_t warmupCounter = 0;

  unsigned long previousMillis10 = 0;
  unsigned long previousMillis20 = 0;

  // Hard caps on charge/discharge power. Zero until the pack is identified.
  uint16_t maxChargePowerW = 0;
  uint16_t maxDischargePowerW = 0;
  // BMS-reported power limits from 0x172, and how many
  // seconds they remain fresh for.
  int32_t bmsChargeLimitW = 0;
  int32_t bmsDischargeLimitW = 0;
  uint8_t bmsLimitValidTime = 0;
  // Latched flags for hysteresis
  bool voltageAtCellMin = false;
  bool voltageAtCellMax = false;

  uint16_t soc = 5000;

  // Diagnostics/status tracking.
  uint32_t tx_count = 0;
  uint32_t rx_count = 0;
  // Positive as long as the cell voltage min/max values are fresh. If they
  // become stale we set max power to zero and open the contactors.
  uint16_t cellVoltageValidTime = 0;
  // Positive if the pack voltage is fresh. Important for the parallel-pack
  // voltage divergence checks.
  uint16_t voltageValidTime = 0;
  int limit_message_counter = 0;
  uint8_t previousState = 0;

  // 0x297 comes in two versions: the full frame (on the BMU's FlexCAN_0) and a cut-down copy (FlexCAN_2)
  // that carries only the HV state (byte 1 bits 0-4) and the contactor status (byte 6 bits 5-6), with
  // every other byte 0. Depending on the wiring we may see either or both. The full frame always has
  // byte 4 bits 6-7 set and a checksum in byte 7, so an all-zero remainder identifies the copy.
  static bool is_297_cut_down(const CAN_frame& f) {
    const uint8_t* d = f.data.u8;
    return d[0] == 0 && d[2] == 0 && d[3] == 0 && d[4] == 0 && d[5] == 0 && d[7] == 0;
  }
  // Byte 0 of the last full 0x297 (bits 1-3 = fault level), used for both versions so they agree.
  uint8_t last297Byte0 = 0;
  // When the "stuck" condition (open, fault level 1 or 3, close requested) was first seen; 0 = not stuck.
  unsigned long stuckSinceMs = 0;

  // UDS sequence states for this battery.
  enum MgUdsState : uint16_t {
    // UDS reset sequence
    MG_STATE_RESET_START = 0x01,
    MG_STATE_RESET_DIAG,  // 0x10 0x03 (extended session)
    MG_STATE_RESET_SEND,  // 0x11 0x01 (ECU reset)

    // Balancing reset loop
    MG_STATE_BAL_START = 0x10,
    MG_STATE_BAL_DIAG,       // 0x10 0x03
    MG_STATE_BAL_PRE_B064,   // 0x22 B0 64 (running time, before the reset)
    MG_STATE_BAL_PRE_REST,   // 0x22 B0 E4 (rest counter, ZS firmware)
    MG_STATE_BAL_PRE_CLOCK,  // 0x22 B0 6D (RTC, R) - read last, just before the reset
    MG_STATE_BAL_RESET,      // 0x11 0x01
    MG_STATE_BAL_POST_START,
    MG_STATE_BAL_POST_CLOCK,  // 0x22 B0 6D early in the new boot
    MG_STATE_BAL_POST_REST,   // 0x22 B0 E4 early in the new boot
    MG_STATE_BAL_POST_B064,   // 0x22 B0 64 early in the new boot
  };
  // CAN reception goes to pieces during OTA, so have long enough timeouts to
  // allow for that.
  static const uint8_t CELL_VOLTAGE_TIMEOUT = 25;  // in seconds
  static const uint8_t VOLTAGE_TIMEOUT = 25;       // in seconds
  static const uint8_t BMS_LIMIT_TIMEOUT = 5;      // in seconds

  // Transmit frames.
  CAN_frame MG_HS_8A = {.FD = false,
                        .ext_ID = false,
                        .DLC = 8,
                        .ID = 0x08A,
                        .data = {0x80, 0x00, 0x00, 0x04, 0x00, 0x02, 0x36, 0xB0}};
};

inline MgGen1Battery::MgGen1Battery(DATALAYER_BATTERY_TYPE* datalayer_ptr, CAN_Interface targetCan,
                                    bool* allowed_contactor_closing_ptr)
    : UdsCanBattery(targetCan) {
  datalayer_battery = datalayer_ptr;
  allowed_contactor_closing = allowed_contactor_closing_ptr;
}

inline MgGen1Battery::MgGen1Battery() : UdsCanBattery() {
  datalayer_battery = &datalayer.battery;
}
