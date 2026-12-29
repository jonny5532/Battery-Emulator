#pragma once

#include "UdsCanBattery.h"

// How an LFP pack's SoC is corrected at the top of a charge. By default the BMS's SoC is written
// over UDS from the cell voltages (see "SoC correction" below). Uncomment to go back to the older
// method, which switches the BMS from drive to AC charge mode to get its own reset to 100%.
//#define MG4_AC_SNAP

class Mg4Battery : public UdsCanBattery {
 public:
  virtual void setup(void);
  virtual void handle_incoming_can_frame(CAN_frame rx_frame);
  virtual uint16_t handle_pid(uint16_t pid, uint32_t value, const uint8_t* data, uint16_t length);
  virtual void update_values();
  virtual void transmit_can(unsigned long currentMillis);

  static constexpr const char* Name = "MG4 battery";

  String get_uds_info_html() override;

  // Sleep/wake (More battery info buttons): shut the pack down the way the car
  // does, then stop all transmission so the BMS can go to sleep.
  bool supports_sleep() override { return true; }
  bool is_sleeping() override;
  void request_sleep() override { sleep_requested = true; }
  void request_wake() override { wake_requested = true; }
  // Balance cycle (More battery info buttons): sleep the pack for a fixed
  // time, then wake it and hold it awake and open while the BMS balances.
  bool supports_balance_cycle() override { return true; }
  bool is_balance_cycle_active() override { return balance_cycle_requested || bal_cycle != BalCycle::OFF; }
  void request_balance_cycle() override { balance_cycle_requested = true; }
  void request_balance_stop() override { balance_stop_requested = true; }
  // Per-cell SoC re-learn (More battery info button): UDS write of DID 0xB094.
  bool supports_cell_soc_relearn() override { return true; }
  bool is_cell_soc_relearn_active() override { return relearn_requested || relearn_state == Relearn::RUNNING; }
  void request_cell_soc_relearn() override { relearn_requested = true; }
  const char* get_dtc_json_filename() override { return "mg_dtc.json"; }

  // Contactor management state machine
  enum class ContactorState {
    WAITING_FOR_PACK,  // Silent: waiting for the first 0x15B state (or grace expiry)
    CLOSING,           // Driving the close sequencer from its start (free-running, see below)
    CLOSED,            // Pack confirmed closed, holding the closed signal levels
    OPENING,           // Open requested, holding the open signal levels
    SHUTTING_DOWN,     // Running the car's graceful open sequence before sleeping
    SLEEPING,          // Transmitting nothing at all, so the BMS can sleep
    WAKING,            // Car-style power-up pattern, waiting for the BMS to talk
    BAL_HOLD,          // Balance cycle: awake with the open levels, never closing
  };

  // Balance cycle phase: OFF, or SLEEP (shutting down, asleep or waking) and
  // HOLD (awake in BAL_HOLD while the BMS balances). QUICK is the automatic
  // short-opening variant, whose steps are in QbStep.
  enum class BalCycle { OFF, SLEEP, HOLD, QUICK };

  // Steps of SHUTTING_DOWN, as captured from the car (see SHUTDOWN_HOLD_T).
  enum class ShutdownPhase {
    HOLD,          // request 0x01, level 0x20; waiting out the hold and for zero current
    REQUEST_OPEN,  // request 0x00, level 0x20; waiting for the pack to report open
    OPEN_HOLD,     // pack open, holding the open levels before going silent
  };

 protected:
  // Visible to tests via subclass; production code treats as private.
  bool batteryIdentified = false;
  // MG4 application security level 1 seed -> key algorithm.
  uint8_t security_access_key(uint8_t level, const uint8_t* seed, uint16_t seed_len, uint8_t* key) const override;
  ContactorState contactorState = ContactorState::WAITING_FOR_PACK;
  bool reclose_blocked = false;

  // Free-running contactor-close sequencer. A single 10ms tick counts
  // transmitted 047/08A frames since boot (paused while WAITING, so the
  // first sequence always starts at 0). Rolling counters derive from the
  // absolute tick so they never jump on state changes; every other signal
  // derives from time-in-sequence (tick - mg4_seq_start) with its own
  // thresholds below, saturating at its final level instead of looping.
  // Threshold values preserve the legacy 800-frame capture timing exactly.
  uint32_t mg4_seq_tick = 0;
  uint32_t mg4_seq_start = 0;

  static constexpr uint32_t SEQ_VAL12_STEP = 252;  // fast ticks till precharge plateau

  static constexpr uint32_t SEQ_08A_REQ_T1 = 190;
  static constexpr uint32_t SEQ_08A_REQ_T2 = 309;  // 190 + 119
  static constexpr uint32_t SEQ_08A_FLAG_T1 = 188;
  static constexpr uint32_t SEQ_08A_FLAG_T2 = 407;  // 188 + 219
  static constexpr uint32_t SEQ_08A_LVL_T1 = 307;
  static constexpr uint32_t SEQ_08A_LVL_T2 = 337;  // 307 + 30

  static constexpr uint32_t SEQ_313_STAT_T1 = 10;
  static constexpr uint32_t SEQ_313_STAT_T2 = 33;  // 10 + 23
  static constexpr int SEQ_313_RAMP_START = 32;
  static constexpr int SEQ_313_RAMP_END = 78;
  static constexpr uint16_t SEQ_313_VALA_MAX = 77;
  static constexpr uint16_t SEQ_313_VALC_MAX = 90;

  static constexpr uint32_t SEQ_314_VAL_T1 = 27;
  static constexpr uint32_t SEQ_314_VAL_T2 = 28;
  static constexpr uint32_t SEQ_314_VAL_T3 = 29;
  static constexpr uint32_t SEQ_314_VAL_T4 = 64;  // 29 + 35
  static constexpr uint32_t SEQ_314_HI_T1 = 27;
  static constexpr uint32_t SEQ_314_HI_T2 = 28;
  static constexpr uint32_t SEQ_314_HI_T3 = 29;
  static constexpr uint32_t SEQ_314_HI_T4 = 31;  // 29 + 2
  static constexpr uint32_t SEQ_314_HI_T5 = 32;
  static constexpr uint32_t SEQ_314_HI_T6 = 64;  // 32 + 32
  static constexpr int SEQ_314_RAMP_START = 44;
  static constexpr int SEQ_314_RAMP_END = 59;
  static constexpr uint16_t SEQ_314_RAMP_MAX = 48;

  // Graceful shutdown and wake timings, in 10ms ticks of the sequencer. The
  // car holds request 0x01 for 6.0s (level 0x40 -> 0x20 after 0.2s) before
  // requesting open, and the pack reports open 0.3-0.8s later.
  static constexpr uint32_t SHUTDOWN_LEVEL_T = 20;
  static constexpr uint32_t SHUTDOWN_HOLD_T = 600;
  // Past the hold, wait up to here for the current to fall, else cancel.
  static constexpr uint32_t SHUTDOWN_HOLD_MAX_T = 1000;
  static constexpr uint32_t SHUTDOWN_OPEN_TIMEOUT_T = 300;
  static constexpr uint32_t SHUTDOWN_OPEN_HOLD_T = 200;
  static constexpr int16_t SHUTDOWN_IDLE_DA = 10;  // |current| below 1A counts as idle
  // Car power-up: request 0x03 (flag 0x04 on the first frame) for ~2s, then 0x00.
  static constexpr uint32_t WAKE_REQ03_T = 200;
  // The BMS counts as silent once nothing has arrived for this long.
  static constexpr unsigned long SLEEP_SILENT_MS = 5000;

  ShutdownPhase shutdown_phase = ShutdownPhase::HOLD;
  uint32_t shutdown_phase_start = 0;
  // Set from the web task, consumed by contactor_state_tick().
  bool sleep_requested = false;
  bool wake_requested = false;
  // Why the last sleep attempt didn't reach SLEEPING, or nullptr.
  const char* sleep_abort_reason = nullptr;
  // Sleep bookkeeping for the info page and log: when SLEEPING began, when
  // the BMS was last heard (0 = not since sleep began), when it first went
  // silent (0 = not yet) and how often it woke up again by itself.
  unsigned long sleep_start_ms = 0;
  unsigned long sleep_last_rx_ms = 0;
  unsigned long sleep_silent_after_ms = 0;
  bool sleep_ever_silent = false;
  uint16_t sleep_self_wakes = 0;
  bool sleep_bms_silent = false;
  // Frames received since the last 10ms tick (set by the CAN receive path).
  uint16_t sleep_rx_count = 0;
  uint32_t sleep_first_rx_id = 0;
  unsigned long last_tick_ms = 0;

  void begin_shutdown();
  void abort_shutdown(ContactorState next, const char* reason);
  void sleep_tick(unsigned long currentMillis);
  bool shutdown_current_idle() const;
  void render_sleep_html(String& html);
  // Worst-case rendered size of the power state section, with the balance
  // cycle block.
  static constexpr uint32_t SLEEP_HTML_BUDGET = 640;

  // ---- Balance cycle ----
  // The BMS only plans balancing in the first ~16s after a wake that follows
  // a valid sleep measured by its RTC, and rest (sleep + time awake with the
  // contactors open) counts towards its triggers: top of charge needs a cell
  // >= 3.362V and 30 min rest; SoC >= 80% or <= 26% needs a spread threshold
  // that falls from 3.0% at 1 min rest to 1.0% at 60 min. Mid-SoC packs never
  // balance. So the cycle is: graceful shutdown, BAL_CYCLE_SLEEP_MS from the
  // BMS going silent, wake, then BAL_HOLD (open levels, limits 0) while any
  // cell has 0x689 minutes left. 0xB0E5 page 6 confirms the sleep counted.
  // Not persisted: a reboot mid-cycle starts up into the normal logic.
  static constexpr unsigned long BAL_CYCLE_SLEEP_MS = 35UL * 60 * 1000;
  static constexpr unsigned long BAL_HOLD_MAX_MS = 13UL * 60 * 60 * 1000;  // 12h target cap plus margin
  // Page 6 must report a valid sleep of at least this long.
  static constexpr uint32_t BAL_SLEEP_ACCEPT_S = BAL_CYCLE_SLEEP_MS / 1000 * 9 / 10;
  // End the cycle if the BMS keeps talking this long after shutdown (or a self-wake).
  static constexpr unsigned long BAL_SILENCE_TIMEOUT_MS = 10UL * 60 * 1000;
  // Full sweeps without the remaining total falling before reporting a pause.
  static constexpr uint8_t BAL_PAUSE_SWEEPS = 2;
  // SoC trigger windows, for explaining "no balancing planned".
  static constexpr uint16_t BAL_HIGH_SOC_CP = 8000;
  static constexpr uint16_t BAL_LOW_SOC_CP = 2600;
  static constexpr uint16_t BAL_TOP_CELL_MV = 3362;
  // Execution pauses at or below this SoC.
  static constexpr uint16_t BAL_INHIBIT_SOC_CP = 1000;

  BalCycle bal_cycle = BalCycle::OFF;
  // Set from the web task, consumed by contactor_state_tick().
  bool balance_cycle_requested = false;
  bool balance_stop_requested = false;
  bool bal_wake_armed = false;  // bal_wake_at_ms is set (the BMS is silent)
  unsigned long bal_wake_at_ms = 0;
  unsigned long bal_noisy_since_ms = 0;  // when the BMS last started talking while asleep
  unsigned long bal_hold_start_ms = 0;
  bool bal_sleep_checked = false;  // 0xB0E5 page 6 accepted
  uint32_t bal_hold_sweeps = 0;    // bal_sweep_count when BAL_HOLD began / last handled
  bool bal_hold_have_sum = false;  // a full sweep has been seen in this hold
  uint32_t bal_hold_prev_sum = 0;
  uint8_t bal_stall_sweeps = 0;
  // Outcome of the last cycle ("" while none has finished).
  char bal_cycle_result[96] = {0};

  void start_bal_cycle();
  void end_bal_cycle(const char* fmt, ...);
  void enter_bal_hold(unsigned long now_ms);
  void leave_bal_hold();
  void bal_hold_tick(unsigned long now_ms);
  const char* bal_no_plan_hint() const;
  const char* bal_inhibit_hint() const;
  void render_bal_cycle_html(String& html);

  // ---- Quick balance (automatic, off by default) ----
  // Gets the BMS to plan balancing with the contactors open for ~30s instead
  // of 35 min. The BMS's sleep time is its RTC at the wake minus a time it
  // last stored when the contactors opened, so moving the RTC forward right
  // after they open makes a sleep of seconds count as a long one. The rest
  // the BMS wants is real, but happens beforehand with the contactors closed:
  // cell targets are sized from the cell voltages at the wake, so the idle
  // time is QB_REST_S.
  // Steps: all of QbCond hold -> re-learn the per-cell SoCs if the BMS's own
  // spread is small, read the RTC and write it back unchanged (all still
  // closed) -> graceful shutdown -> in OPEN_HOLD, RTC +QB_CLOCK_STEP_S -> silent
  // until the BMS sleeps -> wake and close through the normal path -> check the BMS accepted the sleep and balances -> RTC
  // back. See PLAN-quick-balance.md in the emulator repo.
  enum class QbStep : uint8_t {
    IDLE,         // waiting for the start conditions
    RELEARN,      // B094 re-learn running
    WAIT_SPREAD,  // waiting for 0xB0E5 page 1 to show the spread
    READ_CLOCK,   // reading the BMS clock until QB_CLOCK_AGREEING reads in a row agree
    TEST_CLOCK,   // writing it back unchanged, to find out if the BMS allows it
    OPENING,      // SHUTTING_DOWN, including the clock write
    ASLEEP,       // SLEEPING and WAKING
    CHECK,        // closing or closed: is the BMS balancing?
  };
  // Start conditions, in the order they are reported.
  enum QbCond : uint8_t {
    QB_READY,     // identified, closed in drive mode, nothing else going on
    QB_INTERVAL,  // long enough since the last attempt
    QB_TOP_CELL,
    QB_LOW_CELL,
    QB_SPREAD,
    QB_NO_PLAN,  // no balancing minutes left from an earlier plan
    QB_SUPPLY,
    QB_TEMP,
    QB_PAGE1,  // the BMS's own per-cell SoCs are known
    QB_SETTLED,
    QB_REST,
    QB_COND_COUNT,
  };
  // Real rest before the opening, so the cell voltages have settled. The BMS
  // can't check it: moving its clock satisfies its own 30 min limit.
  static constexpr uint32_t QB_REST_S = 30 * 60;
  static constexpr uint16_t QB_TOP_CELL_MV = 3365;  // BAL_TOP_CELL_MV plus a margin
  // NMC: guesses from a typical NMC curve (~95 % SoC, and ~1.8 % at ~11 mV per %
  // near the top). The limits of the NMC packs' BMS aren't known, nor whether its
  // re-learn works, so there is no re-learn: its own spread has to be enough.
  static constexpr uint16_t QB_NMC_TOP_CELL_MV = 4120;
  static constexpr uint16_t QB_NMC_SPREAD_MV = 20;
  static constexpr uint32_t QB_SETTLE_S = 10 * 60;
  static constexpr uint16_t QB_SETTLE_MV = 2;
  static constexpr int32_t QB_MIN_TEMP_DC = 50;  // the OCV table is for 25 C
  static constexpr int32_t QB_MAX_TEMP_DC = 450;
  static constexpr uint32_t QB_RELEARN_BELOW_PCT = 2;  // re-learn if the BMS's whole-% spread is below this
  static constexpr unsigned long QB_RELEARN_MAX_MS = 60UL * 1000;
  static constexpr unsigned long QB_SPREAD_MAX_MS = 6UL * 60 * 1000;  // page 1 is refreshed every ~5 min
  static constexpr int32_t QB_CLOCK_STEP_S = 40 * 60;
  static constexpr uint32_t QB_SLEEP_ACCEPT_S = 30 * 60;
  static constexpr unsigned long QB_CLOCK_TIMEOUT_MS = 5000;
  static constexpr unsigned long QB_CLOCK_READ_GAP_MS = 10000;
  static constexpr uint8_t QB_CLOCK_AGREEING = 3;
  static constexpr uint8_t QB_CLOCK_READS_MAX = 12;
  static constexpr unsigned long QB_CLOCK_READ_MAX_MS = 3UL * 60 * 1000;
  static constexpr int64_t QB_CLOCK_AGREE_S = 2;
  static constexpr unsigned long QB_CLOCK_TEST_MAX_MS = 30UL * 1000;
  static constexpr uint32_t QB_RELEASE_T = 20;         // 10ms ticks of 0x169 without the keep-awake bits
  static constexpr unsigned long QB_SLEEP_MS = 10000;  // from the BMS's last frame to our wake
  static constexpr unsigned long QB_SILENCE_TIMEOUT_MS = 60UL * 1000;
  static constexpr unsigned long QB_CHECK_MAX_MS = 10UL * 60 * 1000;
  static constexpr unsigned long QB_LOG_MIN_MS = 60UL * 1000;
  // Shortened times for the emulator harness and tests, 0 = the real ones.
  // Nothing in Battery-Emulator sets these.
  struct QbTestTimes {
    uint32_t idle_s = 0;
    uint32_t settle_s = 0;
    uint32_t interval_s = 0;
    bool skip_sweep = false;  // don't wait for a full 0x689 sweep (~3.5 min)
  };
  QbTestTimes qb_test;

  QbStep qb_step = QbStep::IDLE;
  unsigned long qb_step_ms = 0;  // when the step began
  bool qb_resting = false;       // qb_rest_ms is set
  unsigned long qb_rest_ms = 0;  // when the current uninterrupted rest began
  // For the info page: the longest rest since startup, and what ended the last
  // one (nullptr = the current, qb_rest_end_dA).
  uint32_t qb_rest_best_s = 0;
  bool qb_rest_ended = false;
  const char* qb_rest_end_why = nullptr;
  int16_t qb_rest_end_dA = 0;
  uint16_t qb_settle_mV = 0;  // highest cell, and since when it stayed within QB_SETTLE_MV
  unsigned long qb_settle_ms = 0;
  bool qb_attempted = false;  // an attempt was made within the minimum interval
  unsigned long qb_attempt_ms = 0;
  uint32_t qb_page1_counter = 0;  // snapshot counter when the re-learn was started
  bool qb_release = false;        // 0x169 without the keep-awake bits
  uint32_t qb_release_tick = 0;
  uint8_t qb_clock_reads = 0;
  uint8_t qb_clock_agreed = 0;   // reads in a row that agree
  unsigned long qb_open_ms = 0;  // when the pack reported open (0 = not)
  unsigned long qb_open_for_ms = 0;
  unsigned long qb_last_eval_ms = 0;
  uint8_t qb_logged = 0xFF;  // the blocking condition last logged
  unsigned long qb_logged_ms = 0;
  char qb_result[128] = {0};
  // Details of the last run, for the info page.
  unsigned long qb_end_ms = 0;
  bool qb_relearned = false;
  bool qb_moved = false;           // the clock move was accepted
  uint8_t qb_clock_disagreed = 0;  // reads that don't fit the one before; a glitch counts twice
  uint32_t qb_slept_s = 0;         // sleep the BMS counted

  // Highest value for the lowest cell that still leaves a 1.5 % SoC spread
  // (0.5 % above the BMS's own limit) below a highest cell of max_mV. The top of
  // the BMS's 25 C OCV table is 97 % at 3342.0 mV, 99 % at 3361.6 mV and 100 % from
  // 3419.3 mV; this line follows it to within 1 mV from QB_TOP_CELL_MV up.
  static int qb_low_cell_max_mV(int max_mV) { return 3347 + ((max_mV < 3419 ? max_mV : 3419) - 3362) / 6; }
  static bool is_lfp();
  uint32_t qb_idle_needed_s() const;
  uint32_t qb_interval_needed_s() const;
  uint32_t bms_cell_soc_spread_pct() const;
  bool qb_condition(uint8_t cond, unsigned long now_ms, char* text, size_t size) const;
  void qb_track_rest(unsigned long now_ms);
  void qb_set_step(QbStep step, unsigned long now_ms);
  void qb_start(unsigned long now_ms);
  void qb_read_clock(unsigned long now_ms);
  void qb_open(unsigned long now_ms);
  void qb_check(unsigned long now_ms);
  void qb_tick(unsigned long now_ms);
  bool qb_open_hold_done(uint32_t t);
  void render_quick_balance_html(String& html);
  static constexpr uint32_t QUICK_BALANCE_HTML_BUDGET = 1536;

  // ---- BMS clock (DID 0xB06D) ----
  // Six plain binary bytes, YY MM DD hh mm ss. Read in any session, written
  // in the extended session with security access. Now and then a read gives
  // the date as 2000-01-01 for a moment, with the right time of day, or
  // as all zeros (seen for ~1s at a time, every 5-40s, in the emulated
  // firmware), so a single read is never trusted.
  enum class BmsClock : uint8_t { IDLE, RUNNING, DONE, FAILED };
  enum class ClockJob : uint8_t { READ, TEST, MOVE, RESTORE };
  static constexpr uint16_t CLOCK_DID = 0xB06D;
  static constexpr uint16_t CLOCK_TIMEOUT = 10;        // per message, 100ms ticks
  static constexpr uint16_t CLOCK_WRITE_TIMEOUT = 30;  // per 78 (response pending), answered ~1.4s later
  static constexpr uint8_t CLOCK_RESTORE_TRIES = 3;
  static constexpr unsigned long CLOCK_RESTORE_RETRY_MS = 60UL * 1000;
  static constexpr int64_t CLOCK_TOLERANCE_S = 5 * 60;
  BmsClock clock_state = BmsClock::IDLE;
  ClockJob clock_job = ClockJob::READ;
  bool clock_refused = false;  // the BMS refused to have its clock moved: don't open again for nothing
  // The clock was, or may have been, moved.
  bool clock_moved = false;
  // The latest read, and the one (before any move) that is taken as right.
  int64_t clock_read_s = 0;
  unsigned long clock_read_ms = 0;
  int64_t clock_ref_s = 0;
  unsigned long clock_ref_ms = 0;
  uint8_t clock_tries = 0;
  unsigned long clock_try_ms = 0;
  char clock_result[80] = {0};

  static bool bms_clock_decode(const uint8_t* b, int64_t* seconds);
  static void bms_clock_encode(int64_t seconds, uint8_t* b);
  bool clock_begin(ClockJob job);
  void clock_finish(bool ok, const char* fmt, ...);
  void clock_sequence_step(uint16_t state, uint8_t sid, const uint8_t* data, uint16_t len);
  void clock_restore_tick(unsigned long now_ms);

  // ---- Per-cell SoC re-learn (DID 0xB094) ----
  // The BMS keeps each cell's SoC as the pack SoC plus a stored offset and
  // never re-learns it from voltages by itself, so an imbalance can sit below
  // the >= 1 % spread that top-of-charge balancing needs. Writing 01 00 to
  // DID 0xB094 (extended session; 7F 2E 78, then 6E B0 94 ~1.2 s later) makes
  // it look up the max and min cell in its 25 C OCV table and store those
  // SoCs. It only takes cells between 1.5 and 3.65 V that move < 10 mV over 5
  // samples. The table reads 100 % from 3.419 V (97 % 3.342, 99 % 3.362) and
  // is flat at 3.339 V from 65 to 85 %, so the learnt spread is SoC(max) -
  // SoC(min) on that curve: 0 when every cell is above ~3.42 V (straight after
  // a charge), tens of % when the min cell is on the plateau. Best with rested
  // cells, max ~3.36-3.42 V, min ~3.342-3.36 V. The learnt spread survives a
  // sleep; balancing is decided at the next wake after a valid sleep.
  enum Mg4UdsState : uint16_t {
    RELEARN_START = 1,
    RELEARN_SESSION,  // 10 03
    RELEARN_WRITE,    // 2E B0 94 01 00, or 2E B0 46 <SoC> (see start_soc_write)
    CLOCK_START,      // BMS clock, see BmsClock
    CLOCK_SESSION,    // 10 03
    CLOCK_READ,       // 22 B0 6D
    CLOCK_WRITE,      // 2E B0 6D YY MM DD hh mm ss
  };
  enum class Relearn : uint8_t { IDLE, RUNNING, DONE, FAILED };
  static constexpr uint16_t RELEARN_DID = 0xB094;
  // The LFP BMS ignores cells at or above this (its end-of-charge voltage), but
  // still answers that it accepted the request. The NMC packs' limit isn't known,
  // so there MAX_CELL_VOLTAGE_NMC_MV is used.
  static constexpr uint16_t RELEARN_MAX_CELL_MV = 3650;
  static constexpr uint16_t RELEARN_MIN_CELL_MV = 1500;
  static constexpr uint16_t RELEARN_OCV_FULL_MV = 3419;     // reads 100 % from here up
  static constexpr uint16_t RELEARN_PLATEAU_TOP_MV = 3342;  // 97 %; below it the curve is (nearly) flat
  static constexpr uint16_t RELEARN_LOWER_KNEE_MV = 3290;   // below here it is steep again
  static constexpr uint16_t RELEARN_SESSION_TIMEOUT = 20;   // 100ms ticks
  static constexpr uint16_t RELEARN_WRITE_TIMEOUT = 30;     // per 78 (response pending), 100ms ticks
  // Set from the web task, consumed by relearn_tick().
  bool relearn_requested = false;
  Relearn relearn_state = Relearn::IDLE;
  unsigned long relearn_at_ms = 0;  // when it was sent / finished
  uint16_t relearn_max_mV = 0;      // cell max / min when it was sent
  uint16_t relearn_min_mV = 0;
  uint16_t relearn_soc_cp = 0;  // the BMS's pack SoC when it was sent
  char relearn_result[160] = {0};

  // The two UDS writes that change the BMS's SoC share one sequence (session, then write): the
  // re-learn above, and DID 0xB046, which sets the pack SoC (0.1 %/bit) directly. 0xB046 also sets
  // every per-cell SoC to that value, so it wipes the spread that balancing needs.
  static constexpr uint16_t SET_SOC_DID = 0xB046;
  static constexpr uint16_t RELEARN_VALUE = 0x0100;
  uint16_t soc_write_did = RELEARN_DID;
  uint16_t soc_write_value = RELEARN_VALUE;
  Relearn soc_write_state = Relearn::IDLE;  // the last write, either DID
  char soc_write_error[96] = {0};           // why it failed
  bool start_soc_write(uint16_t did, uint16_t value);
  bool start_relearn(unsigned long now_ms, uint16_t max_mV, uint16_t min_mV);
  void soc_write_finish(bool ok, const char* fmt, ...);

  void relearn_tick(unsigned long now_ms);
  void relearn_finish(bool ok, const char* fmt, ...);
  const char* relearn_hint(uint16_t max_mV, uint16_t min_mV) const;
  void render_relearn_html(String& html);
  static constexpr uint32_t RELEARN_HTML_BUDGET = 400;
  void on_uds_sequence_step(uint16_t state, uint8_t sid, const uint8_t* data, uint16_t len) override;
  void on_uds_sequence_timeout(uint16_t state) override;

  // ---- BMS mode (drive vs charge), display only ----
  // 0x4E1 (BMS NM) b7 is the partial network: 0x01 default, 0x13 AC, 0x04 DC,
  // 0x20 V2L. Driving = contactors closed (0x15B state 7) with PN 0x01;
  // charging = any other PN.
  static constexpr uint8_t NM_PN_DEFAULT = 0x01;
  bool bms_pn_received = false;
  uint8_t bms_pn = 0;  // 0x4E1 b7
  bool bms_closed() const;
  bool bms_driving() const;
  bool bms_charging() const;
  const char* bms_mode_label() const;
  void render_mode_html(String& html);
  // Worst-case rendered size of the BMS mode line.
  static constexpr uint32_t MODE_HTML_BUDGET = 96;

  // Summary section at the top of the info page: the values most often asked
  // for when diagnosing a pack, gathered from the sections below.
  void render_summary_html(String& html);
  // Worst-case rendered size of the summary, excluding the mode line.
  static constexpr uint32_t SUMMARY_HTML_BUDGET = 1024;

  // Drive-mode car frames (found by emulating the pack firmware, matching the
  // driving car's FD bus). The original 0x313 template came from an AC-charge
  // log: its PDU 0x000402 b5 = 0xF2 and close status b6 = 1/3/5 make the BMS
  // join the AC-charge network (0x4E1 PN 0x13) and close in charge mode. The
  // driving car sends b5 = 0xF0, b6 = 0x01 throughout. With those alone the
  // pack stays in drive mode but never closes: its drive close also needs
  // 0x169 PDU 0x010002 b3 bits 7..6 non-zero (the car sends b3 = 0x88).
  // Set false for the legacy frames (AC-charge 0x313, no 0x169).
  static constexpr bool DRIVE_MODE_FRAMES = true;
  uint8_t cnt169 = 0;  // 0x169 PDU 0x010002 counter, 0..14

  static constexpr uint32_t SEQ_FAST_CNT_PHASE = 11;
  static constexpr uint32_t SEQ_SLOW_CNT_PHASE = 7;

  static uint8_t seq_08a_request(uint32_t t);
  static uint8_t seq_08a_flag(uint32_t t);
  static uint8_t seq_08a_level(uint32_t t);
  static uint8_t seq_313_stat(uint32_t t);
  static uint8_t seq_314_val(uint32_t t);
  static uint8_t seq_314_hi(uint32_t t);
  static uint8_t seq_cnt15(uint32_t tick, uint8_t base, uint32_t phase);

  // Constants controlling the snapping attempt mechanism. The BMS will snap the
  // SoC to 100% (resetting its internal coulomb counter) when a cell hits 3.75V
  // briefly. We want to do this carefully to avoid charging cells to 3.75V on a
  // regular basis:
  // - Don't try the snap if the SoC is already high enough (drift not worth
  //   correcting)
  // - Set a max current limit of 5A during the attempt, but also a 3A min
  //   average current limit, so we don't trickle charge the cells up to 3.75V.
  //   The whole snapping cycle should be quick, and the cells should relax back
  //   down to a sane voltage once it is over.
  // - From 3.68V/cell the 5A clamp overrides the BMS's own charge limit from
  //   0x17E, which drops straight to 0 once a cell reaches ~3.70V, short of
  //   the 3.75V the snap needs. Below 3.68V a BMS cut is for some other reason
  //   and is respected. The limits below bound how long the override can last.
  // - Give up on reaching absorption unless the pack is between 5C and 45C.
  // - Give up 30 seconds after first reaching 3.75V/cell (dips back under
  //   don't restart the timer), or 15 minutes after entering absorption.
  // - Abort if we ever hit 3.76V/cell. This sits just below the 3.765V
  //   MAX_CELL_VOLTAGE_LFP_MV, where safety.cpp blocks charging and raises
  //   EVENT_CELL_OVER_VOLTAGE, so a normal snap never raises that event.
  // - Once the attempt has ended (for any reason), cap the working max cell
  //   voltage at SNAP_ABSORB_MV so the pack runs normally below the knee, and
  //   don't try again till we've discharged back down below SNAP_RESET_MV.
  //   Report 100% SoC from SNAP_ABSORB_MV until the cells fall below
  //   SNAP_HOLD_MV.
  static constexpr int32_t SNAP_ABSORB_MV = 3650;
  static constexpr int32_t SNAP_OVER_MV = 3750;
  static constexpr int32_t SNAP_OVER_S = 30;
  static constexpr int32_t SNAP_ABSORB_MAX_S = 900;      // give up this long after entering absorption
  static constexpr int32_t SNAP_BMS_OVERRIDE_MV = 3680;  // clamp overrides the BMS limit from here
  static constexpr int32_t SNAP_MIN_TEMP_DC = 50;        // give up unless cell temps are above this...
  static constexpr int32_t SNAP_MAX_TEMP_DC = 450;       // ...and below this
  static constexpr int32_t SNAP_ABORT_MV = 3760;
  static constexpr int32_t SNAP_SKIP_MV = 3600;   // no-drift check threshold
  static constexpr int32_t SNAP_SKIP_SOC = 9800;  // skip snap if BMS SoC here
  static constexpr int32_t SNAP_RESET_MV = 3450;
  static constexpr int32_t SNAP_HOLD_MV = 3600;  // forced 100% SoC held down to here
  static constexpr int32_t SNAP_MAX_DA = 20;     // 2A max during snap
  static constexpr int32_t SNAP_MIN_DA = 10;     // 1A min during snap
  static constexpr float SNAP_EMA_ALPHA = 1.0f / 30;

  bool snapEnded = false;
  // Seconds since cell max first reached SNAP_OVER_MV in this attempt.
  int32_t snap_over_s = 0;
  // Seconds since the attempt entered absorption.
  int32_t snap_absorb_s = 0;
  float snap_ema_dA = 0.0f;
  // Latched once cell max reaches SNAP_ABSORB_MV during an armed snap, so the
  // 5A clamp doesn't drop out (and back in) when the reduced current lets the
  // cell voltage sag back under the threshold. Cleared at SNAP_RESET_MV.
  bool snapAbsorbing = false;
  // Forced 100% SoC once the snap has ended: set at SNAP_ABSORB_MV, released
  // below SNAP_HOLD_MV.
  bool snapHoldFull = false;

  void snap_tick();
  void snap_tick_attempt(uint16_t cell_max_mV);
  bool snap_should_force_soc();
  int32_t snap_clamp_power_W();

  // The 3.75V drive-mode snap above, for BMS firmware that resets its SoC in drive. Off: replaced
  // by the AC-switch snap or the SoC correction below.
  static constexpr bool SNAP_IN_DRIVE = false;

#ifdef MG4_AC_SNAP
  // ---- SoC snap via a drive -> AC switch (BMS firmware 43A12430R9) ----
  // This firmware only resets its SoC to 100% in a charge mode, never in drive. Its AC charge
  // manager declares the charge complete once max cell >= ~3.64V (3.6383V + 0.93mV/A) with the
  // current <= ~10A for 30s, and the SoC then snaps. It aborts the AC charge if max cell >= 3.66V
  // for 10s. The pack can be moved from drive into AC charge mode without opening the contactors,
  // by changing 0x313 PDU 0x000402 b5 to 0xF2 with close status b6 1 (1s) -> 3 (2.3s) -> 5 and
  // stopping 0x169; going back to the drive frames completes the SoC ramp at once.
  // Sequence:
  // - Runs at the top of every charge, also as a safety net: from SNAP_AC_TAPER_MV the charge
  //   limit tapers linearly to SNAP_AC_DA at SNAP_AC_TRIGGER_MV, then holds SNAP_AC_DA.
  // - After SNAP_AC_SETTLE_S at that current (the cells drop back as the charge current falls),
  //   wait for cell max >= SNAP_AC_TRIGGER_MV again, then switch on a good isolation reading.
  // - Isolation (0x30B PDU 0x519, every 100ms): the BMS cycles a measured value (~7-12s), 0x3FFF
  //   (>= 8.19M, ~12s) and 0x7FFF (no result while measuring, ~26-32s). Each frame is classed as
  //   good (0x3FFF or >= SNAP_AC_ISO_BAD_BELOW counts), bad (< SNAP_AC_ISO_BAD_BELOW: the BMS's own
  //   270k P1EB2 threshold, which drops it out of AC charge within 40ms) or neutral (bit 14 set).
  //   The switch starts on a good reading (with SNAP_AC_ISO_CONFIRM, only on the second good
  //   reading of a cycle), so the ~32s to charge complete falls in a SNAP_AC_ISO_WINDOW_S window
  //   that only a bad reading can spoil. Low readings come from the inverter and are effectively
  //   independent between cycles, so waiting for a run of good cycles doesn't help.
  // - Switch to the AC frames. Hold SNAP_AC_DA, cut to 0 at SNAP_AC_HOLD_MAX_MV (resume below
  //   SNAP_AC_RESUME_MV), until the BMS SoC rises SNAP_AC_SOC_RISE_CP above its value at the
  //   switch (the post-charge-complete ramp), then switch straight back to drive.
  // - Back in drive: success if the BMS reports >= SNAP_AC_DONE_SOC_CP. Otherwise retry after
  //   SNAP_AC_RETRY_S, up to SNAP_AC_MAX_TRIES per charge.
  // - Abort to drive: isolation low, contactors not closed, or SNAP_AC_TIMEOUT_S in AC (the BMS
  //   itself leaves AC charge 60s after the switch without charge complete).
  // - Skipped (no switch; the 1A taper still applies) if the BMS already reports
  //   >= SNAP_AC_FULL_SOC_CP: its SoC couldn't show the ramp, so success couldn't be verified, and
  //   the correction would be at most SNAP_AC_SOC_RISE_CP.
  // - Blocked while the BMS woke
  //   with a cell >= SNAP_AC_WAKE_MV: at every wake it keeps a "maybe full" mark until max cell
  //   has been under ~3.409V (and the pack under ~356V) for 10s without a break, and refuses the
  //   AC switch while the mark is set and the cells are above ~3.414V. A spell of
  //   SNAP_AC_WAKE_CLEAR_S below SNAP_AC_WAKE_MV lifts our block. That is below the SNAP_RESET_MV
  //   re-arm, so a blocked charge goes straight to DONE (charge stops at the trigger) rather than
  //   waiting at 1A.
  // - After success or giving up, charge is tapered to stop at SNAP_AC_TRIGGER_MV until cell max
  //   falls below SNAP_RESET_MV, which re-arms.
  static constexpr int32_t SNAP_AC_TRIGGER_MV = 3645;
  static constexpr int32_t SNAP_AC_HOLD_MAX_MV = 3655;
  static constexpr int32_t SNAP_AC_RESUME_MV = 3650;
  static constexpr int32_t SNAP_AC_DA = 10;               // 1A
  static constexpr int16_t SNAP_AC_MAX_MEASURED_DA = 30;  // don't switch while drawing more than 3A
  static constexpr uint16_t SNAP_AC_ISO_BAD_BELOW = 540;  // counts of 500 ohm: 270 kOhm
  static constexpr int32_t SNAP_AC_ISO_WINDOW_S = 35;
  // Start only on the second good reading of a cycle (a good value out of 0x7FFF, then another
  // good value with no 0x7FFF between): fewer aborts (bench ~2.4% vs ~3%) but longer waits
  // (typical ~100s vs ~60s).
  static constexpr bool SNAP_AC_ISO_CONFIRM = false;
  static constexpr int32_t SNAP_AC_WAIT_MAX_S = 30 * 60;  // give up waiting for the cells at 1A
  static constexpr int32_t SNAP_AC_SETTLE_S = 30;         // at 1A before the cells count again
  // In AC mode: the BMS fires charge complete ~32s after the switch at the earliest, and its SoC
  // then climbs slowly (~0.1% per 10s at 98%) until we go back to drive.
  static constexpr int32_t SNAP_AC_TIMEOUT_S = 70;
  // Back in drive: waiting for the SoC to show 100% and 0x4E1 PN to return to 0x01 (~10s).
  static constexpr int32_t SNAP_AC_RETURN_S = 30;
  // Warn if the BMS still reports a charge PN this long after we went back to the drive frames.
  static constexpr int32_t SNAP_AC_MODE_WARN_S = 30;
  static constexpr int32_t SNAP_AC_RETRY_S = 60;
  static constexpr uint8_t SNAP_AC_MAX_TRIES = 10;     // ~2 min per failed attempt
  static constexpr uint16_t SNAP_AC_SOC_RISE_CP = 20;  // 0.2%: 1A adds ~0.02%/min
  static constexpr uint16_t SNAP_AC_DONE_SOC_CP = 9950;
  static constexpr uint16_t SNAP_AC_FULL_SOC_CP = 10000 - SNAP_AC_SOC_RISE_CP;
  static constexpr int32_t SNAP_AC_TAPER_MV = 3600;
  static constexpr int32_t SNAP_AC_WAKE_MV = 3405;
  static constexpr int32_t SNAP_AC_WAKE_WINDOW_MS = 15000;  // after the BMS starts talking
  static constexpr int32_t SNAP_AC_WAKE_CLEAR_S = 12;
  // Stretch of the 10ms sequencer for the AC close status: 1 until 1s, 3 until 3.3s, then 5.
  static constexpr uint32_t SNAP_AC_STAT3_T = 100;
  static constexpr uint32_t SNAP_AC_STAT5_T = 330;

  enum class AcSnap : uint8_t {
    ARMED,      // charging normally, cell max below the trigger
    WAIT,       // clamped to 1A, waiting for the cells and the isolation
    SWITCHING,  // AC frames, waiting for the charge complete SoC ramp
    RETURNING,  // drive frames again, waiting for the SoC to show 100%
    COOLDOWN,   // drive, 1A, before another attempt
    DONE,       // succeeded, skipped or gave up; re-arms below SNAP_RESET_MV
  };
  AcSnap acsnap = AcSnap::ARMED;
  int32_t acsnap_state_s = 0;  // seconds in the current state
  // Isolation readings, classified per frame in record_isolation().
  uint16_t iso_prev_raw = 0xFFFF;  // last raw 0x519 value, to spot a new reading
  uint8_t iso_good_in_cycle = 0;   // distinct good readings since the last 0x7FFF / bad one
  bool acsnap_iso_bad = false;     // a bad reading arrived since the switch
  uint16_t acsnap_iso_bad_raw = 0;
  bool acsnap_iso_window_logged = false;
  const char* acsnap_abort_reason = nullptr;  // why SWITCHING went back to drive early
  uint8_t acsnap_tries = 0;
  uint16_t acsnap_soc_at_switch = 0;
  uint32_t acsnap_switch_tick = 0;  // mg4_seq_tick when the AC frames started
  bool acsnap_cut = false;          // over SNAP_AC_HOLD_MAX_MV: charge cut to 0
  // 0x4E1 PN went to 0x13 during this attempt. It only shows the BMS joined the AC network: a
  // refused switch (wake mark) also reports 0x13 while the BMS stays in drive internally.
  bool acsnap_saw_ac_pn = false;
  int32_t acsnap_mode_mismatch_s = 0;  // seconds on drive frames with the BMS reporting a charge PN
  // Wake check: armed when the BMS starts talking with the pack open, blocks while a cell was at
  // or above SNAP_AC_WAKE_MV in the first SNAP_AC_WAKE_WINDOW_MS.
  bool acsnap_wake_watch = false;
  unsigned long acsnap_wake_start_ms = 0;
  bool acsnap_wake_blocked = false;
  int32_t acsnap_wake_low_s = 0;
  bool acsnap_bms_seen = false;
  bool acsnap_wake_high = false;
  uint8_t acsnap_wake_state = 0xFF;  // first 0x15B contactor state in the wake window
  unsigned long acsnap_last_12c_ms = 0;
  int32_t iso_freshness = 0;  // seconds since the last isolation broadcast, counting down
  char acsnap_result[96] = {0};

  bool acsnap_ac_frames() const { return acsnap == AcSnap::SWITCHING; }
  void acsnap_tick();
  void acsnap_set(AcSnap next);
  void acsnap_finish(const char* fmt, ...);
  void acsnap_wake_tick(unsigned long now_ms);
  bool acsnap_iso_ready() const;                     // the latest reading may start the window
  int32_t acsnap_limit_W(int32_t upstream_W) const;  // upstream_W: the limit so far; < 0: no clamp
  const char* acsnap_label() const;
  void render_acsnap_html(String& html);
  static constexpr uint32_t ACSNAP_HTML_BUDGET = 256;
#else
  // ---- SoC correction from the cell voltages (LFP) ----
  // The BMS counts coulombs, and on LFP it drifts badly both ways. The cell voltage only says
  // much about the SoC near the two ends, so there are four corrections, each a UDS write that
  // works in drive with the contactors closed (measured by emulating BMS firmware 43A12430R9):
  //
  // - TOP_LOW, cells full but the BMS reads low: re-learn (0xB094), which reads 100% with the
  //   highest cell >= 3.419V and the lowest >= ~3.306V. The charge limit tapers from
  //   SOCFIX_TAPER_MV to SOCFIX_HOLD_DA at SOCFIX_TOP_MV, and "full" is SOCFIX_TOP_HOLD_S there at
  //   low current. An inverter that can't hold 1A stops and lets the cells relax, so staying
  //   above SOCFIX_REARM_MV for SOCFIX_TOP_SETTLE_S after reaching SOCFIX_TOP_MV counts too.
  //   Charge then stops at SOCFIX_TOP_MV until the cells fall below SOCFIX_REARM_MV.
  // - TOP_HIGH, the BMS reads full but the cells aren't: it cuts its charge limit to 0, so the
  //   pack could never reach the top to be corrected. Set its SoC (0xB046) down to
  //   SOCFIX_STEP_CP, and again each time it counts back up, until the cells get to
  //   SOCFIX_TOP_MV. The re-learn is no use here: the OCV curve is flat (true 85% read 64%).
  //   Under charge the cells sit above their OCV, so below SOCFIX_NOT_FULL_MV (99%) is conclusive;
  //   at rest they must be off the knee altogether (97%) for longer.
  // - BOTTOM_HIGH, cells nearly empty but the BMS reads high: re-learn. Sag under load makes it
  //   read slightly low, the safe side.
  // - BOTTOM_LOW, the BMS reads nearly empty but the rested cells aren't: re-learn. It reads low
  //   (true 40% read 25%) but frees the energy until the next full charge.
  //
  // Between those voltages nothing is done: a few mV there are worth tens of %. Every write
  // changes the per-cell SoCs that balancing is planned from, so small errors are left alone.
  enum class SocFix : uint8_t { NONE, TOP_LOW, TOP_HIGH, BOTTOM_HIGH, BOTTOM_LOW };
  enum class SocFixState : uint8_t {
    WATCHING,
    WRITING,    // UDS write in progress
    VERIFYING,  // accepted, waiting for the BMS to report the new SoC
  };

  static constexpr int32_t SOCFIX_TAPER_MV = 3500;
  static constexpr int32_t SOCFIX_TOP_MV = 3550;
  static constexpr int32_t SOCFIX_TOP_HYST_MV = 10;
  static constexpr int32_t SOCFIX_CUT_MV = 3600;     // no charge at all from here...
  static constexpr int32_t SOCFIX_RESUME_MV = 3580;  // ...until below this
  static constexpr int32_t SOCFIX_REARM_MV = 3450;
  static constexpr int32_t SOCFIX_HOLD_DA = 10;   // 1A requested at the top
  static constexpr int32_t SOCFIX_QUIET_DA = 30;  // measured current that counts as holding
  static constexpr int32_t SOCFIX_TOP_HOLD_S = 30;
  static constexpr int32_t SOCFIX_TOP_SETTLE_S = 120;
  static constexpr int32_t SOCFIX_TOP_MAX_S = 30 * 60;  // give up on the current ever going quiet

  static constexpr uint16_t SOCFIX_FULL_CP = 9900;  // the BMS claims full from here
  static constexpr uint16_t SOCFIX_GOOD_CP = 9700;  // near enough to full, not worth a write
  static constexpr uint16_t SOCFIX_STEP_CP = 9500;
  static constexpr uint16_t SOCFIX_HOLD_MIN_CP = 9200;  // stop reporting 99% once discharged to here
  static constexpr int32_t SOCFIX_NOT_FULL_MV = 3360;
  static constexpr int32_t SOCFIX_NOT_FULL_REST_MV = 3342;
  static constexpr int32_t SOCFIX_FULLISH_MV = 3400;  // a "full" BMS is believed from here up
  static constexpr int32_t SOCFIX_CHARGING_DA = 20;

  static constexpr int32_t SOCFIX_EMPTY_MV = 3200;  // ~8%
  static constexpr int32_t SOCFIX_EMPTY_DA = 50;
  static constexpr uint16_t SOCFIX_EMPTY_CP = 1500;
  static constexpr int32_t SOCFIX_NOT_EMPTY_MV = 3250;  // ~15%
  static constexpr uint16_t SOCFIX_NOT_EMPTY_CP = 800;
  static constexpr int32_t SOCFIX_LEFT_EMPTY_MV = 3290;

  static constexpr int32_t SOCFIX_REST_DA = 10;
  static constexpr int32_t SOCFIX_LOAD_S = 60;   // condition held, with current flowing
  static constexpr int32_t SOCFIX_REST_S = 300;  // condition held at rest: the cells must relax
  static constexpr int32_t SOCFIX_MIN_TEMP_DC = 50;
  static constexpr int32_t SOCFIX_MAX_TEMP_DC = 450;

  static constexpr uint16_t SOCFIX_MIN_CHANGE_CP = 300;  // a bottom correction must move it this far
  static constexpr int32_t SOCFIX_WRITE_MAX_S = 60;
  static constexpr int32_t SOCFIX_VERIFY_S = 10;
  static constexpr int32_t SOCFIX_COOLDOWN_S = 60;         // between writes
  static constexpr int32_t SOCFIX_FAIL_COOLDOWN_S = 3600;  // after SOCFIX_MAX_FAILS in a row
  static constexpr uint8_t SOCFIX_MAX_FAILS = 3;

  SocFixState socfix_state = SocFixState::WATCHING;
  SocFix socfix_kind = SocFix::NONE;  // the correction in progress, or the last one
  int32_t socfix_state_s = 0;
  int32_t socfix_cooldown_s = 0;
  uint8_t socfix_fails = 0;  // in a row
  uint16_t socfix_before_cp = 0;
  uint32_t socfix_count = 0;  // corrections made since startup
  // Seconds each condition has held.
  int32_t socfix_high_charge_s = 0;
  int32_t socfix_high_rest_s = 0;
  int32_t socfix_empty_s = 0;
  int32_t socfix_not_empty_s = 0;
  // Top of charge, all cleared below SOCFIX_REARM_MV.
  bool socfix_top_reached = false;  // a cell got to SOCFIX_TOP_MV
  bool socfix_top_full = false;     // held there long enough: full, whatever the BMS says
  bool socfix_top_done = false;     // corrected, not needed or given up: charge stops
  int32_t socfix_top_s = 0;
  int32_t socfix_top_hold_s = 0;
  int32_t socfix_top_settle_s = 0;
  bool socfix_cut = false;
  // The BMS's "full" was confirmed by the cells, and it hasn't been discharged much since.
  bool socfix_full_trusted = false;
  // Stepping the BMS down: report 99% rather than the sawtooth.
  bool socfix_report_hold = false;
  // One try per visit to the bottom, in case the re-learn can't move the SoC enough.
  bool socfix_empty_tried = false;
  bool socfix_not_empty_tried = false;
  char socfix_result[128] = {0};

  void socfix_tick();
  void socfix_top_tick(bool ready);
  void socfix_write(SocFix kind);
  void socfix_write_tick();
  void socfix_failed(const char* why);
  int32_t socfix_limit_W(int32_t upstream_W);  // upstream_W: the limit so far; < 0: no clamp
  static const char* socfix_label(SocFix kind);
  void render_socfix_html(String& html);
  static constexpr uint32_t SOCFIX_HTML_BUDGET = 320;
#endif

  // The SoC to report: the BMS's, unless the cells say otherwise at the top.
  uint16_t reported_soc();

  // ---- Per-cell balancing remaining time ----
  // The BMS debug stream on 0x689 carries a 50-slot multiplex (payload byte 0
  // = 0x92, byte 1 = slot). Slot 0x0D walks the pack cells one at a time
  // (1-based pack cell number in byte 6, a new cell every 2s, ~3.5 minutes per
  // sweep) with that cell's remaining balancing time in minutes in bytes 2-3
  // (big-endian). The BMS sizes a target (up to 720 min) per cell after a rest,
  // keeps it in NvM across sleeps and counts it down while the cell bleeds;
  // 0 = nothing to balance. Confirmed by emulating the firmware: two cells
  // balancing with 12 h targets reported 719 and 718 min. BAL_NOT_SEEN until
  // that cell has been reported.
  static constexpr uint8_t BAL_SLOT = 0x0D;
  static constexpr uint8_t BAL_MAX_CELLS = 120;  // MG HS gen2 has 120 cells
  static constexpr uint16_t BAL_NOT_SEEN = 0xFFFF;
  // Worst-case rendered size: header and 0x309 status text plus
  // "120: 1092h15m<br>" per cell.
  static constexpr uint32_t BAL_HTML_BUDGET = 448 + BAL_MAX_CELLS * 18;

  uint16_t bal_demand[BAL_MAX_CELLS];
  // Last cell index reported on slot 0x0D (0 = none yet), to spot each sweep
  // wrapping round. The last complete sweep's total remaining minutes, cells
  // with time left and longest time, and a count of complete sweeps.
  uint8_t bal_last_cell = 0;
  uint32_t bal_last_sum = 0;
  uint16_t bal_last_nonzero = 0;
  uint16_t bal_last_max = 0;
  bool bal_have_sum = false;
  uint32_t bal_sweep_count = 0;

  void bal_sweep_complete();
  void bal_reset();

  // ---- 0x309: 12V supply and balancing-running flag ----
  // 0x309 carries 12-byte sub-PDUs (3-byte ID, length 8, 8 data bytes).
  // Sub-PDU 0x000518 data byte 4 is the BMS's 12V supply, 0.1V/bit. Sub-PDU
  // 0x000517 data byte 5 bit 1 is set while balancing is running (bit 6
  // toggles by itself, bits 3-4 are set from ~2s after wake). Running a
  // planned balance stops at a 12V supply <= 12.1V and only restarts at
  // >= 12.4V, ~10s later; it also stops ~1 min into a pack current above 2A
  // (either way) and restarts ~11s after the current drops. While stopped,
  // the 0x689 minutes don't fall. Measured by emulating the firmware, see
  // docs/external/balancing-pause.md in the emulator repo.
  static constexpr uint32_t BAL_309_SUPPLY_PDU = 0x000518;
  static constexpr uint32_t BAL_309_FLAG_PDU = 0x000517;
  static constexpr uint8_t BAL_RUNNING_BIT = 0x02;
  static constexpr uint8_t BAL_12V_STOP_DV = 121;
  static constexpr uint8_t BAL_12V_RESTART_DV = 124;
  static constexpr int16_t BAL_INHIBIT_CURRENT_DA = 20;

  bool bal_flag_seen = false;  // 0x309 balancing flag received since the last wake
  bool bal_running = false;    // the BMS is balancing right now
  uint8_t bms_12v_dV = 0;      // 0 = not reported since the last wake

  // Sub-PDU 0x000518 data bytes 6-7 (big endian) are the BMS's DC link
  // voltage, measured after the contactors: 0.25V/bit, 0xFFFF while it isn't
  // measuring (contactors and precharge relay open). The BMS's precharge check
  // needs it to reach 95% of the pack voltage within ~1s of the precharge relay
  // closing, or it gives up with P0C78-00. Confirmed against a real vehicle
  // capture and by emulating the firmware. The first sample after the relay
  // closes can be implausible (seen: 3420V).
  static constexpr uint16_t LINK_309_INVALID = 0xFFFF;
  uint16_t bms_link_raw = LINK_309_INVALID;
  // Per-sample precharge logging: armed when we enter CLOSING, disarmed when
  // the pack leaves precharge, so a close the pack gave up on doesn't keep
  // logging while we sit in CLOSING.
  bool precharge_log_armed = false;
  bool precharge_log_was_closing = false;

  bool precharge_attempt_active();
  void log_precharge_sample(const char* what);

  void render_balancing_html(String& html);

  // ---- Balancing gate status (DID 0xB0E5) ----
  // 24 bytes = six big-endian 32-bit words, multiplexed: every read returns the
  // next of 7 pages (word 0 = page number 1..7), so one page arrives per poll.
  // The BMS truncates its float values to whole numbers.
  // Page 1 is a snapshot the BMS refreshes every ~5 min: word 1 = a flag (seen
  // 1, briefly 0 as the snapshot is refreshed), word 2 = snapshot counter,
  // word 3 / word 4 = the highest / lowest per-cell SoC (%), word 5 = pack SoC
  // (%). The per-cell max - min is the spread that top-of-charge balancing
  // needs >= 1 %.
  // Page 6 carries the inputs that gate new balancing decisions: word 1 = how
  // long the BMS slept before this wake (s, from its RTC; balancing needs a
  // valid sleep of 2 s .. ~1 year), word 2 = 1 with a valid sleep (0 seen
  // without one), word 3 = SoC % gained while charging in the previous
  // session (from its NvM snapshot; not a balancing input), word 5 = rest
  // time (s) = sleep + time awake with the contactors open (top-of-charge
  // balancing needs >= 30 min). The other pages are kept raw.
  // (DID 0xB11A, polled before, is a 16-byte status from an
  // unrelated table: it did not change while the emulated BMS balanced.)
  static constexpr uint16_t BAL_STATUS_LEN = 24;
  static constexpr uint8_t BAL_STATUS_PAGES = 7;
  static constexpr uint8_t BAL_STATUS_WORDS = 5;  // after the page number
  static constexpr uint8_t BAL_CELL_SOC_PAGE = 1;
  static constexpr uint8_t BAL_GATE_PAGE = 6;
  static constexpr uint32_t BAL_MIN_SLEEP_S = 2;
  static constexpr uint32_t BAL_TOP_REST_S = 30 * 60;
  static constexpr uint32_t BAL_TOP_SPREAD_PCT = 1;

  bool bal_page_seen[BAL_STATUS_PAGES] = {false};
  uint32_t bal_page[BAL_STATUS_PAGES][BAL_STATUS_WORDS] = {{0}};
  uint32_t bal_status_polls = 0;

  void record_bal_status(const uint8_t* data, uint16_t length);
  void render_bal_status_html(String& html);
  void render_sleep_rest_html(String& html);
  void render_cell_soc_spread_html(String& html);
  // Worst-case rendered size of the status section.
  static constexpr uint32_t BAL_STATUS_HTML_BUDGET = 1024;

 private:
  static const uint16_t MAX_CELL_DEVIATION_LFP_MV = 400;
  static const uint16_t MAX_CELL_DEVIATION_NMC_MV = 150;

  static const uint16_t WORKING_MAX_MARGIN_MV = 10;
  // LFP gets a wider margin so the event limit clears the snap abort
  // threshold while the working max stays at 3750mV.
  static const uint16_t WORKING_MAX_MARGIN_LFP_MV = 15;
  static const uint16_t WORKING_MIN_MARGIN_MV = 300;

  static const uint16_t MAX_CELL_VOLTAGE_LFP_MV = 3750 + WORKING_MAX_MARGIN_LFP_MV;
  static const uint16_t MIN_CELL_VOLTAGE_LFP_MV = 2500;
  static const uint16_t MAX_CELL_VOLTAGE_NMC_MV = 4200 + WORKING_MAX_MARGIN_MV;
  static const uint16_t MIN_CELL_VOLTAGE_NMC_MV = 2700;

  int32_t working_cell_min_mV = 0;
  int32_t working_cell_max_mV = 0;
  // Latched flags for cell-voltage hysteresis (persist between update_values calls)
  bool voltageAtCellMax = false;
  bool voltageAtCellMin = false;
  int32_t cell_voltage_freshness = 0;
  int32_t soc_freshness = 0;
  uint16_t bms_soc_centipercent = 0;  // last SoC reported in 0x15B
  int32_t temp_freshness = 0;

  // The BMS's own power limits from 0x17E, before our hard caps.
  uint32_t bms_max_charge_W = 0;
  uint32_t bms_max_discharge_W = 0;
  int32_t bms_limit_freshness = 0;

  int16_t module_temperatures_dC[12] = {0};
  int16_t module_temps_received = 0;

  // For monitoring the actual battery-reported contactor state.
  struct PackContactorFeedback {
    bool received = false;
    uint8_t state = 0xFF;  // 0xFF = no data yet
    bool isClosed() const { return received && state == 7; }
    bool isPrecharging() const { return received && state == 11; }
    const char* label() const {
      if (isClosed()) {
        return "Closed";
      }
      if (isPrecharging()) {
        return "Precharge";
      }
      if (received && state == 3) {
        return "Open";
      }
      return "Unknown";
    }
    uint8_t contactsEngaged() const { return isClosed() ? 1 : (isPrecharging() ? 3 : 0); }
  };

  char ntsc_serial[29] = {0};  // eg: 0AFPEG10879103D7N3000095
  PackContactorFeedback pack_contactors;
  unsigned long contactorWaitStartMillis = 0;

  // Automatic-reclose guard. A pack that opens by itself (e.g. HV isolation
  // fault) must not be reclosed forever: reclose timestamps form a sliding
  // window, and RECLOSE_TRIP_COUNT recloses within RECLOSE_WINDOW_MS latches
  // the drive in OPENING and raises a fatal event. A manual open/close
  // (homepage button / estop) resets the tracker so the user can retry.
  static constexpr int RECLOSE_TRIP_COUNT = 10;
  static constexpr unsigned long RECLOSE_WINDOW_MS = 300000;  // 300 s
  unsigned long reclose_times[RECLOSE_TRIP_COUNT] = {0};
  int reclose_count = 0;  // valid entries in reclose_times
  int reclose_pos = 0;    // next write index (oldest entry when full)
  bool last_equipment_stop = false;

  uint32_t calculate_max_discharge_power_W();
  uint32_t calculate_max_charge_power_W();
  void identify_battery();
  void update_047_08a();
  void update_313_314();
  void update_169();
  void contactor_state_tick(unsigned long currentMillis);
  void reset_reclose_tracker();
  bool record_contactor_reclose(unsigned long now_ms);

  unsigned long lastTickMillis = 0;

  unsigned long previousMillis10 = 0;   // will store last time a 10ms CAN Message was send
  unsigned long previousMillis100 = 0;  // will store last time a 100ms CAN Message was send

  static const uint16_t POLL_BATTERY_VOLTAGE = 0xB042;
  static const uint16_t POLL_BATTERY_CURRENT = 0xB043;
  static const uint16_t POLL_BATTERY_SOC = 0xB046;
  static const uint16_t POLL_MIN_CELL_TEMPERATURE = 0xB057;
  static const uint16_t POLL_MAX_CELL_TEMPERATURE = 0xB056;
  static const uint16_t POLL_BATTERY_SOH = 0xB061;
  static const uint16_t POLL_BALANCING_STATUS = 0xB0E5;
  static const uint16_t POLL_ECU_HARDWARE_NUMBER = 0xF192;
  static const uint16_t POLL_ECU_SOFTWARE_NUMBER = 0xF194;
  static const uint16_t POLL_VIN = 0xF190;

  // ECU identifier payloads (10 ASCII characters each)
  uint8_t pid_ecu_hw_number[10] = {0};
  uint8_t pid_ecu_sw_number[10] = {0};
  uint8_t pid_vin[17] = {0};

  // Pack-reported isolation resistance from the 0x30B broadcast (the same
  // value as PID 0xB045), a 14-bit count scaled by 500 to get ohms. Keep a
  // 1 Hz ring of recent raw counts so the info page can dump a plottable
  // series, and the lowest valid count seen with the contactors open and
  // closed (ISO_NONE until one is seen).
  static constexpr uint32_t ISO_OHMS_PER_COUNT = 500;
  static constexpr int ISO_HISTORY_SAMPLES = 120;  // 2 minutes at 1 Hz
  static constexpr uint16_t ISO_NONE = 0xFFFF;
  bool iso_bcast_received = false;
  bool iso_bcast_valid = false;
  uint16_t iso_bcast_raw = 0;
  uint16_t iso_min_open_raw = ISO_NONE;
  uint16_t iso_min_closed_raw = ISO_NONE;
  void record_isolation(uint16_t v);
  uint16_t iso_history[ISO_HISTORY_SAMPLES] = {0};
  uint16_t iso_history_count = 0;
  uint16_t iso_history_head = 0;  // next write position

  CAN_frame MG4_4F3_FD = {.FD = true,
                          .ext_ID = false,
                          .DLC = 8,
                          .ID = 0x4F3,
                          .data = {0xF3, 0x10, 0x48, 0x00, 0xFF, 0xFF, 0x00, 0x11}};
  // Static templates for the generated frames. update_047_08a /
  // update_313_314 patch only the dynamic bytes (counters, sequenced steps,
  // ramps, voltage plateaus) plus CRCs; everything else here is sent as-is.
  CAN_frame MG4_047_FD = {.FD = true,
                          .ext_ID = false,
                          .DLC = 24,
                          .ID = 0x047,
                          .data = {0x00, 0x01, 0x27, 0x08, 0x00, 0x00, 0x80, 0x04, 0x00, 0x00, 0x0C, 0x01,
                                   0x00, 0x01, 0x48, 0x08, 0x00, 0x00, 0x6A, 0x06, 0x9F, 0xFF, 0xF0, 0xFF}};
  CAN_frame MG4_08A_FD = {
      .FD = true,
      .ext_ID = false,
      .DLC = 48,
      .ID = 0x08A,
      .data = {0x00, 0x01, 0x18, 0x08, 0x00, 0x00, 0x75, 0x2F, 0x75, 0x30, 0x75, 0x30, 0x00, 0x01, 0x00, 0x08,
               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7F, 0xFF, 0x00, 0x01, 0x53, 0x08, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}};
  CAN_frame MG4_313_FD = {
      .FD = true,
      .ext_ID = false,
      .DLC = 48,
      .ID = 0x313,
      .data = {0x00, 0x04, 0x02, 0x08, 0x00, 0x00, 0x3D, 0x54, 0x55, 0xF2, 0x00, 0xE7, 0x00, 0x04, 0x00, 0x08,
               0x00, 0x01, 0x00, 0x78, 0x80, 0x08, 0x69, 0x00, 0x00, 0x04, 0x01, 0x08, 0x00, 0x00, 0xFF, 0x4C,
               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}};
  // 0x169 as the driving car sends it every 20ms, reduced to PDU 0x010002
  // (the other three PDUs in the car's 48-byte frame make no difference):
  // b0 CRC, b1 counter 0..14, b2 0x64 (13.0 V at 0.1 V + 3.0 V; the car
  // sends 12.7-14.3 V), b3 0x88 (bits 7..6 = 2 is the drive-close enable),
  // b4 0x20. update_169 patches the counter and CRC.
  CAN_frame MG4_169_FD = {.FD = true,
                          .ext_ID = false,
                          .DLC = 12,
                          .ID = 0x169,
                          .data = {0x01, 0x00, 0x02, 0x08, 0x00, 0x00, 0x64, 0x88, 0x20, 0x00, 0x00, 0x00}};
  CAN_frame MG4_314_FD = {.FD = true,
                          .ext_ID = false,
                          .DLC = 24,
                          .ID = 0x314,
                          .data = {0x00, 0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00, 0x7F, 0xE4, 0x40, 0x56,
                                   0x00, 0x04, 0x05, 0x08, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x04, 0xE0, 0x41}};
};
