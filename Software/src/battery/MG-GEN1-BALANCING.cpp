// EXPERIMENTAL: MG Gen1 balancing via the UDS "reset loop".
//
// Implements the "Reset loop (when the wake input can't be pulled low)" section of
// experiments/mg5/emu/docs/balancing_strategy.md. Summary:
//
//  - The BMU balances only if, at boot, the rest time (RTC minus a stored stamp) is over
//    1800 s (MG5 NMC) or a temperature-dependent 60 min to 6 h (LFP and ZS, see
//    BAL_REST_TEMP_MARGIN_DC),
//    the contactors stay open until it has evaluated the cells (~9.04 s after boot),
//    and they are then closed. Current doesn't matter after that (see "Current doesn't
//    matter" in balancing.md: the earlier 'current stops it' was an emulator artefact).
//  - The stamp is 0x9435 after a real shutdown, but 0x9343 after a UDS reset. 0x9435 is
//    rewritten 120 s into each boot and 0x9343 ~600 s in (both then every 600 s). A UDS reset
//    (10 03, 11 01) writes neither and restarts the timers, so resetting every boot before
//    120 s freezes both stamps while the RTC keeps counting.
//
// Sequence:
//  1. Hold the contactors open (0x08A without a close request, vehicle frames keep going).
//  2. First reset: R0 = clock just before 11 01. T0 = R0 + 5 s. (A longer "head start" boot
//     doesn't work: after a reset the rest is measured from the 0x9343 stamp, written ~600 s into
//     a boot, so any boot after R0 that runs long enough moves it.)
//  3. Loop: each boot, reset again before R + 110 s (we use R + 100 s).
//  4. Once the clock read just before a reset is >= T0 + the required rest, that reset is the final
//     one. For LFP/ZS the requirement is re-chosen from the pack temperature before every reset, so
//     a pack that cools past a threshold during the loop simply loops for longer.
//     If the BMU has a working rest counter (DID 0xB0E4, ZS firmware), T0 is taken from that
//     instead of R0, and it is read again after the final reset: if the rest didn't survive, the
//     loop carries on rather than closing for nothing.
//  5. Final boot: keep the contactors open >= 9.1 s after the reset reply (we wait 12 s after
//     the reply and 10 s after the BMU frames reappear), then let the normal logic close them.
//  6. Confirm 0x293 byte 1 (cells selected) != 0 within ~0.5 s of HV state 3. Power is held at 0 and
//     battery_allows_contactor_closing stays false until then, and both are released once balancing
//     is confirmed: the BMU keeps balancing with current flowing.
//  7. If it shows 0 cells, open at once (an attached inverter may start up if left powered) and
//     reset. The stored stamp is only rewritten 120 s into a boot, so a brief close doesn't lose
//     the rest. Then rest for longer (BAL_PROBE_STEP_S, or BAL_PROBE_STEP_NMC_S) and try again, as
//     the limit isn't known for every firmware.
//
// All times measured against the ESP's millis() are anchored to the moment a clock reply
// arrived; the clock DID only has whole seconds, which errs on the safe side for deadlines
// (see "Timing reference" in the strategy doc).

#include <stdarg.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "../communication/can/comm_can.h"
#include "../datalayer/datalayer.h"
#include "../devboard/utils/events.h"
#include "../devboard/utils/logging.h"
#include "MG-GEN1-BATTERY.h"

// ---- Tunables (seconds unless noted) ----

// Which stamp the BMU measures the rest from depends on its history: 0x9435 (written 120 s into a
// boot, then every 600 s) after a real shutdown, 0x9343 (written ~600 s into a boot, then every
// 600 s) after a UDS reset (seen in the emulator with --log-rest). So no boot after R0 may reach
// 120 s: then neither stamp is written after R0, both are at or before R0, and T0 = R0.
// The 5 s covers the whole-second clock (the rest must be strictly over 1800 s).
static constexpr uint32_t BAL_HEADSTART_T0_OFFSET_S = 5;
// Loop boots are reset this long after R. Must stay under BAL_LOOP_DEADLINE_S.
// (Resetting within ~5 s would avoid all EEPROM writes, at the cost of ~20x more boots.)
static constexpr uint32_t BAL_LOOP_INTERVAL_S = 100;
// Soft deadline for a loop boot (the doc's "reset before R + 110 s").
static constexpr uint32_t BAL_LOOP_DEADLINE_S = 110;
// The first boot (after R0) is an ordinary short boot too.
static constexpr uint32_t BAL_HEADSTART_RESET_AFTER_S = BAL_LOOP_INTERVAL_S;
// The first stamp write (0x9435) comes 120 s into a boot. If more than this has passed since R,
// the stamp may have moved and T0 is pushed forward.
static constexpr uint32_t BAL_STAMP_WRITE_S = 120;
static constexpr uint32_t BAL_HEADSTART_STAMP_WRITE_S = BAL_STAMP_WRITE_S;
// Rest needed by the MG5 (NMC) firmware: strictly more than 1800 s. All margin is already in T0.
static constexpr uint32_t BAL_REST_REQUIRED_NMC_S = 1800;
// LFP and MG ZS firmware: rest in minutes, must be strictly more than a limit chosen from
// the pack temperature T at wake (average of two cell-NTC temperatures, about (min + max) / 2):
// T >= 20 C: 60 min, 0-20 C: 120 min, -10-0 C: 180 min, below -10 C: 360 min, no valid T: 850 min.
// See experiments/mg5/emu/docs_zs/README.md "Rest time needed vs temperature". Measured on the ZS LFP
// firmware; for the ZS 44 kWh NMC pack it is an assumption (30 min reportedly didn't work at 11 C).
// The limit is picked from T minus this margin: 0x2A2 has ~0.5 C steps, and the BMU's own average
// can sit a little below what 0x2A2 reports. Near a breakpoint this costs one band (e.g. 120 min
// instead of 60 at 20-22 C) rather than a whole wasted loop.
static constexpr int16_t BAL_REST_TEMP_MARGIN_DC = 20;
// 0x2A2 must have carried valid temperatures this recently, or T counts as unknown.
static constexpr uint32_t BAL_TEMP_STALE_MS = 10000;
// Extra seconds added when scheduling the reset that should land on the target clock.
static constexpr uint32_t BAL_TARGET_SLACK_S = 2;

// Final boot hold (ms): from the 51 01 reply, and from the BMU frames reappearing.
static constexpr uint32_t BAL_FINAL_HOLD_AFTER_REPLY_MS = 12000;
static constexpr uint32_t BAL_FINAL_HOLD_AFTER_FRAMES_MS = 10000;
// How long 0x293 byte 1 must stay 0 before the session counts as ended.
static constexpr uint32_t BAL_END_SETTLE_MS = 2000;
// After HV state 3, how long to wait for 0x293 to show cells selected. Kept short because an attached
// inverter may start up. The emulator shows the count 60-140 ms after HV state 3 (MG5 and ZS); 0x293
// comes every 50 ms. Needs a few frames too, up to the hard limit if they aren't arriving.
static constexpr uint32_t BAL_CONFIRM_MS = 500;
static constexpr uint8_t BAL_CONFIRM_MIN_FRAMES = 5;
static constexpr uint32_t BAL_CONFIRM_MAX_MS = 1000;
// Tick period while closing/confirming (100 ms otherwise).
static constexpr uint32_t BAL_FAST_TICK_MS = 10;
// After a probe with 0 cells, rest this much longer before the next, up to the maximum. First for LFP and
// the ZS, then for the other NMC packs. The MG5's cell SOCs are still settling after its 30 min limit
// (spread 5% at 32 min, 8% at 60 min in the emulator; it needs 3%), so more rest can help there too.
static constexpr uint32_t BAL_PROBE_STEP_S = 60 * 60;
static constexpr uint32_t BAL_PROBE_MAX_REST_S = 6 * 3600;
static constexpr uint32_t BAL_PROBE_STEP_NMC_S = 30 * 60;
static constexpr uint32_t BAL_PROBE_MAX_REST_NMC_S = 2 * 3600;
// How long to wait for the contactors to close once the inverter allows it.
static constexpr uint32_t BAL_CLOSE_TIMEOUT_MS = 60000;
// Initial opening: need the BMU to report open for this long, give up after the timeout.
static constexpr uint32_t BAL_OPEN_SETTLE_MS = 1000;
static constexpr uint32_t BAL_OPEN_TIMEOUT_MS = 30000;
// After a failed probe, the reset must come within 120 s of the final boot, so that the stamp doesn't
// move. Later than this after that boot, it's too late to open and reset in time.
static constexpr uint32_t BAL_PROBE_RETRY_WINDOW_MS = 90000;
// Read the clock and 0xB064 this long into each new boot.
static constexpr uint32_t BAL_POSTBOOT_DELAY_MS = 3000;
// Retry delay and limit for failed UDS steps.
static constexpr uint32_t BAL_STEP_RETRY_MS = 1000;
static constexpr uint8_t BAL_MAX_CONSECUTIVE_FAILURES = 6;
// A UDS sequence taking longer than this is treated as lost.
static constexpr uint32_t BAL_SEQ_WATCHDOG_MS = 20000;
// A gap in BMU frames longer than this counts as the BMU going silent (rebooting). Its fastest
// frames come every 20 ms; a reboot leaves at least ~130 ms (the emulator's reboot, with a 50 ms
// reset hold, gives ~130-180 ms; real hardware is likely longer).
static constexpr uint32_t BAL_FRAME_GAP_MS = 110;
// UDS pause after a reset reply (100 ms ticks): the BMU answers UDS again from ~1.1 s.
static constexpr uint16_t BAL_POST_RESET_UDS_PAUSE = 25;
// UDS step timeouts (100 ms ticks).
static constexpr uint16_t BAL_UDS_TIMEOUT = 10;
static constexpr uint16_t BAL_UDS_TIMEOUT_RESET = 50;
// Suppress CAN error events around each reset.
static constexpr uint32_t BAL_IGNORE_CAN_ERRORS_MS = 10000;

// Rest counter (DID 0xB0E4): it counts seconds if two reads at least this far apart agree with
// millis() to within the tolerance.
static constexpr uint32_t BAL_RESTDID_MIN_SPAN_MS = 10000;
static constexpr int32_t BAL_RESTDID_TOLERANCE_S = 3;
// Longest rest the firmware accepts; anything above this isn't a rest time.
static constexpr uint32_t BAL_RESTDID_MAX_S = 365UL * 86400UL;
// Give up once the rest has rolled back this many times in a run...
static constexpr uint8_t BAL_MAX_REST_LOST = 3;
// ...or this many times straight after a failed probe: then even a brief close costs the rest, and
// trying again would only keep closing the contactors for nothing.
static constexpr uint8_t BAL_MAX_PROBE_LOST = 2;
// Allowance when comparing the rest from before a failed probe with the one after the reset.
static constexpr uint32_t BAL_PROBE_LOST_TOLERANCE_S = 30;
// Longest run from Start to balancing. Extended if the rest needed is longer (no valid temperature).
static constexpr uint32_t BAL_RUN_MAX_S = 12 * 3600;
static constexpr uint32_t BAL_RUN_MARGIN_S = 2 * 3600;

static constexpr uint16_t DID_RTC = 0xB06D;           // year-2000, month, day, h, m, s
static constexpr uint16_t DID_RUNNING_TIME = 0xB064;  // u32 seconds, float32-quantised
static constexpr uint16_t DID_REST_TIME = 0xB0E4;     // bytes 0-3: rest at boot + uptime, s (ZS firmware)

// Milliseconds from t to now, or 0 if t is later than now. Needed because the two clocks differ:
// balancing_tick() gets Battery-Emulator's currentMillis, read at the top of the main loop, but
// timestamps are taken with millis() (in bal_set_phase(), the CAN receive handlers, ...), which
// can be a few ms ahead. A plain now - t then wraps to ~4.29e9: that made OPENING time out on its
// very first tick on real hardware.
static unsigned long bal_since(unsigned long now, unsigned long t) {
  return (long)(now - t) > 0 ? now - t : 0;
}

// Seconds from 2000-01-01 00:00:00 (BMU clock, no time zone).
static int32_t bal_days_from_civil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int32_t)doe - 719468;
}

static bool bal_parse_clock(const uint8_t* b, uint32_t* out) {
  const unsigned yy = b[0], mo = b[1], dd = b[2], hh = b[3], mi = b[4], ss = b[5];
  if (mo < 1 || mo > 12 || dd < 1 || dd > 31 || hh > 23 || mi > 59 || ss > 59) {
    return false;
  }
  const int32_t days = bal_days_from_civil(2000 + yy, mo, dd) - bal_days_from_civil(2000, 1, 1);
  *out = (uint32_t)days * 86400u + hh * 3600u + mi * 60u + ss;
  return true;
}

static void bal_format_clock(uint32_t t, char* buf, size_t n) {
  if (t == 0) {
    snprintf(buf, n, "-");
    return;
  }
  // civil_from_days
  int32_t z = (int32_t)(t / 86400) + bal_days_from_civil(2000, 1, 1) + 719468;
  const uint32_t secs = t % 86400;
  const int32_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = (unsigned)(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int y = (int)yoe + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned d = doy - (153 * mp + 2) / 5 + 1;
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;
  y += (m <= 2);
  snprintf(buf, n, "%04d-%02u-%02u %02u:%02u:%02u", y, m, d, (unsigned)(secs / 3600), (unsigned)(secs / 60 % 60),
           (unsigned)(secs % 60));
}

static const char* bal_phase_name(uint8_t p) {
  switch (p) {
    case 0:
      return "IDLE";
    case 1:
      return "OPENING";
    case 2:
      return "HEADSTART_RESET";
    case 3:
      return "HEADSTART_WAIT";
    case 4:
      return "LOOP_RESET";
    case 5:
      return "LOOP_WAIT";
    case 6:
      return "FINAL_RESET";
    case 7:
      return "FINAL_HOLD";
    case 8:
      return "CLOSING";
    case 9:
      return "CONFIRMING";
    case 10:
      return "BALANCING";
    case 11:
      return "STOPPED";
    case 12:
      return "FAILED";
    case 13:
      return "ERROR";
    case 14:
      return "COMPLETED";
    case 15:
      return "LEVEL";
    case 16:
      return "ABORTED";
  }
  return "?";
}

static const char* bal_phase_help(uint8_t p) {
  switch (p) {
    case 0:
      return "Not running. Press Start Balancing below to begin.";
    case 1:
      return "Holding the contactors open (power held at 0) until the BMU reports them open.";
    case 2:
      return "First reset: 10 03, read 0xB064 and the clock (R0), then 11 01. From here no boot may reach 120 s, so "
             "neither stamp (0x9435, 0x9343) moves: T0 = R0 + 5 s.";
    case 3:
      return "First boot running. Must be reset before R0 + 120 s so no stamp is written; scheduled at R0 + 100 s.";
    case 4:
      return "Loop reset: 10 03, read 0xB064 and the clock (R), then 11 01.";
    case 5:
      return "Loop boot running. Must be reset before R + 120 s so the stamp doesn't move; scheduled at R + 100 s.";
    case 6:
      return "Final reset: the clock read is at least T0 + the required rest (30 min MG5 NMC; 60 min or more "
             "LFP/ZS, by temperature), so the next boot sees enough rest.";
    case 7:
      return "Final boot: contactors held open while the BMU evaluates the cells (done ~9.04 s after boot).";
    case 8:
      return "Hold released: waiting for the normal contactor logic to close (needs inverter permission, battery "
             "identified, fresh voltages).";
    case 9:
      return "Contactors closed: waiting up to 0.5 s for 0x293 byte 1 (cells selected) to go non-zero. If it doesn't, "
             "they open again at once.";
    case 10:
      return "BMU is balancing (0x293 byte 1 = cells still selected). Power released: the pack can be used while it "
             "balances. The session lasts 8 h; cells at least 0.25% SOC over the target all run to the end, so the "
             "count usually stays flat and only steps down early for cells that were just over the target.";
    case 11:
      return "Stopped by the user. Normal operation resumed.";
    case 12:
      return "Contactors closed but balancing didn't start. Normal operation resumed. Check the preconditions (spread "
             ">= 3% SOC, fault level <= 1, SOC > 5%, temperatures valid).";
    case 13:
      return "Gave up (see the log). Normal operation resumed.";
    case 14:
      return "The BMU finished the session normally (0x293 byte 2 bit 2 set as the cell count dropped to 0). Another "
             "session needs a new rest and evaluation.";
    case 15:
      return "Not needed: after the full rest, the BMU's highest and lowest cell SOC are within 2%, and it only "
             "balances from 3%. The contactors weren't closed for this. Normal operation resumed.";
    case 16:
      return "Balancing stopped before the session ended: 0x293 byte 1 dropped to 0 without the completed bit. "
             "Usually a newly active fault (read 19 02 09) or the contactors opening; it won't resume this power "
             "cycle.";
  }
  return "";
}

static const char* bal_hv_state_name(uint8_t s) {
  switch (s) {
    case 0:
      return "checking";
    case 1:
      return "open";
    case 2:
      return "precharge";
    case 3:
      return "closed";
    case 0xF:
      return "fault";
    case 0xFF:
      return "not seen";
  }
  return "other";
}

static const char* bal_contactor_status_name(uint8_t s) {
  switch (s) {
    case 0:
      return "open";
    case 1:
      return "closed";
    case 2:
      return "transition";
    case 3:
      return "fault";
  }
  return "not seen";
}

// ---- Public entry points (called from the web task) ----

void MgGen1Battery::initiate_balancing() {
  bal_start_requested = true;
}

void MgGen1Battery::end_balancing() {
  bal_stop_requested = true;
}

bool MgGen1Battery::is_balancing_active() {
  return bal_phase_active();
}

// ---- Helpers ----

bool MgGen1Battery::bal_phase_active() const {
  return bal_phase != BAL_IDLE && bal_phase != BAL_STOPPED && bal_phase != BAL_FAILED && bal_phase != BAL_ERROR &&
         bal_phase != BAL_COMPLETED && bal_phase != BAL_ABORTED && bal_phase != BAL_LEVEL;
}

bool MgGen1Battery::bal_holds_contactors_open() const {
  switch (bal_phase) {
    case BAL_OPENING:
    case BAL_HEADSTART_RESET:
    case BAL_HEADSTART_WAIT:
    case BAL_LOOP_RESET:
    case BAL_LOOP_WAIT:
    case BAL_FINAL_RESET:
    case BAL_FINAL_HOLD:
      return true;
    default:
      return false;
  }
}

bool MgGen1Battery::bal_holds_power_zero() const {
  // Zero until balancing is confirmed. After that the inverter can use the pack: the BMU
  // balances through current in either direction. A newly active fault still ends balancing
  // for the power cycle, so heavy use that trips a BMU warning will cut the session short.
  return bal_phase_active() && bal_phase != BAL_BALANCING;
}

void MgGen1Battery::bal_log(const char* fmt, ...) {
  BalLogLine& line = bal_log_lines[bal_log_head];
  line.ms = millis();
  va_list args;
  va_start(args, fmt);
  vsnprintf(line.text, sizeof(line.text), fmt, args);
  va_end(args);
  bal_log_head = (bal_log_head + 1) % BAL_LOG_LINES;
  if (bal_log_count < BAL_LOG_LINES) {
    bal_log_count++;
  }
  logging.printf("[MG BAL] %s\n", line.text);
}

void MgGen1Battery::bal_set_phase(BalPhase phase, const char* why) {
  bal_log("%s -> %s: %s", bal_phase_name(bal_phase), bal_phase_name(phase), why);
  bal_phase = phase;
  bal_phase_since_ms = millis();
  snprintf(bal_status, sizeof(bal_status), "%s", why);
}

// Starts a reset sequence (10 03, 22 B064, 22 B06D, 11 01). The kind is only the intent:
// a LOOP reset becomes FINAL if the clock has reached T0 + the required rest.
void MgGen1Battery::bal_begin_reset(BalResetKind kind) {
  bal_reset_kind = kind;
  bal_next_reset_ms = 0;
  bal_retry_at_ms = millis();  // start as soon as the UDS layer is free
  bal_seq_running = false;
  switch (kind) {
    case BAL_KIND_HEADSTART:
      bal_set_phase(BAL_HEADSTART_RESET, "first reset");
      break;
    case BAL_KIND_LOOP:
      bal_set_phase(BAL_LOOP_RESET, "loop reset due");
      break;
    case BAL_KIND_FINAL:
      bal_set_phase(BAL_FINAL_RESET, "final reset");
      break;
  }
}

void MgGen1Battery::bal_step_failed(uint16_t state, const char* why) {
  bal_seq_running = false;
  if (state >= MG_STATE_BAL_POST_START) {
    // Post-boot reads are diagnostics only; don't retry or count them.
    bal_log("post-boot read (state %02X) failed: %s", state, why);
    bal_postboot_due_ms = 0;
    return;
  }
  bal_consecutive_failures++;
  bal_log("UDS step %02X failed (%u/%u): %s", state, bal_consecutive_failures, BAL_MAX_CONSECUTIVE_FAILURES, why);
  if (bal_consecutive_failures >= BAL_MAX_CONSECUTIVE_FAILURES) {
    bal_set_phase(BAL_ERROR, "too many consecutive UDS failures");
    return;
  }
  bal_retry_at_ms = millis() + BAL_STEP_RETRY_MS;
}

void MgGen1Battery::bal_track_bmu_frame(unsigned long now) {
  if (bal_last_bmu_frame_ms != 0 && bal_since(now, bal_last_bmu_frame_ms) > BAL_FRAME_GAP_MS) {
    bal_last_gap_ms = bal_since(now, bal_last_bmu_frame_ms);
    bal_frames_back_ms = now;
    const bool after_reset = bal_reset_sent_ms != 0 && bal_since(now, bal_reset_sent_ms) < 30000;
    if (after_reset) {
      bal_gap_since_reset = true;
      // Attach to the newest boot record if it belongs to this reset.
      if (bal_boot_count > 0) {
        BalBoot& b = bal_boots[(bal_boot_head + BAL_BOOT_HISTORY - 1) % BAL_BOOT_HISTORY];
        if (b.n == bal_boot_count && b.gap_ms == 0) {
          b.gap_ms = bal_last_gap_ms;
        }
      }
    }
    if (bal_phase_active()) {
      bal_log("BMU frames back after %u ms of silence%s", (unsigned)bal_last_gap_ms,
              after_reset ? " (reboot after our reset)" : " (unexpected!)");
    } else {
      logging.printf("[MG BAL] BMU frames back after %u ms of silence\n", (unsigned)bal_last_gap_ms);
    }
  }
  bal_last_bmu_frame_ms = now;
}

void MgGen1Battery::bal_handle_0x297(const CAN_frame& rx) {
  const uint8_t hv = rx.data.u8[1] & 0x1F;
  const uint8_t cs = (rx.data.u8[6] >> 5) & 0x03;
  // The cut-down copy of 0x297 has only the HV state and contactor status; keep the other
  // signals from the last full frame.
  const bool full = !is_297_cut_down(rx);
  const uint8_t fl = full ? (rx.data.u8[0] >> 1) & 0x07 : bal_fault_level;
  const uint8_t wc = full ? (rx.data.u8[2] >> 4) & 0x0F : bal_warning;
  if (bal_phase_active()) {
    if (hv != bal_hv_state) {
      bal_log("0x297 HV state %u (%s) -> %u (%s)", bal_hv_state, bal_hv_state_name(bal_hv_state), hv,
              bal_hv_state_name(hv));
    }
    if (cs != bal_contactor_status) {
      bal_log("0x297 contactor status %s -> %s", bal_contactor_status_name(bal_contactor_status),
              bal_contactor_status_name(cs));
    }
    if (fl != bal_fault_level) {
      bal_log("0x297 fault level %u -> %u%s", bal_fault_level, fl, fl > 1 ? " (balancing needs <= 1)" : "");
    }
    if (wc != bal_warning) {
      bal_log("0x297 warning code %X -> %X%s", bal_warning, wc, wc == 0xE ? " (none)" : "");
    }
  }
  bal_hv_state = hv;
  bal_contactor_status = cs;
  bal_fault_level = fl;
  bal_warning = wc;
  if (full) {
    bal_hvil_ok = (rx.data.u8[6] & 0x80) != 0;
  }
  bal_last_297_ms = millis();
}

void MgGen1Battery::bal_handle_0x293(const CAN_frame& rx) {
  memcpy(bal_293_raw, rx.data.u8, 8);
  const uint8_t cells = rx.data.u8[1];
  // Not byte 3 bit 0: a ZS 44 kWh NMC pack sets it whenever the contactors are closed, which made an
  // attempt with 0 cells selected look like a success.
  const bool flag = cells != 0;
  const bool completed = (rx.data.u8[2] & 0x04) != 0;
  const bool active = bal_phase_active();

  if (completed != bal_completed_bit && bal_293_seen) {
    if (active) {
      bal_log("0x293 session-completed bit %u -> %u (byte2=%02X)", bal_completed_bit, completed, rx.data.u8[2]);
    }
  }
  bal_completed_bit = completed;
  if (completed && bal_balancing_flag) {
    bal_completed_latched = true;
  }

  if (cells != bal_cells_selected && bal_293_seen && flag && bal_balancing_flag) {
    if (active) {
      bal_log("0x293 cells selected %u -> %u", bal_cells_selected, cells);
    }
  }
  bal_cells_selected = cells;
  if (bal_phase == BAL_CONFIRMING && bal_293_since_close < 0xFF) {
    bal_293_since_close++;
  }

  if (!bal_293_seen || flag != bal_balancing_flag) {
    if (bal_293_seen) {
      if (active) {
        bal_log("0x293 balancing %s: %u cells selected (byte1=%02X byte2=%02X byte3=%02X)%s", flag ? "on" : "off",
                cells, rx.data.u8[1], rx.data.u8[2], rx.data.u8[3],
                flag ? "" : (bal_completed_latched ? ", session completed" : ", NOT completed (aborted)"));
      } else {
        logging.printf("[MG BAL] 0x293 balancing -> %u (%u cells)\n", flag, cells);
      }
    }
    if (flag && !bal_balancing_flag) {
      bal_cells_at_start = cells;
      bal_completed_latched = completed;
      bal_balancing_since_ms = millis();
    }
    bal_balancing_flag = flag;
    bal_flag_changed_ms = millis();
  }
  bal_293_seen = true;
}

// ---- UDS sequence handling ----

void MgGen1Battery::bal_on_step(uint16_t state, uint8_t sid, const uint8_t* data, uint16_t len) {
  if (!bal_phase_active()) {
    // Stopped while a step was in flight; let it end.
    bal_seq_running = false;
    return;
  }
  const unsigned long now = millis();

  if (sid == 0x7F && state != MG_STATE_BAL_START && state != MG_STATE_BAL_POST_START) {
    char why[40];
    snprintf(why, sizeof(why), "negative response, NRC %02X", len >= 3 ? data[2] : 0);
    if (state == MG_STATE_BAL_PRE_B064) {
      // Not essential: carry on.
      bal_log("0xB064 read refused (%s), continuing", why);
      bal_send_after_b064(state);
      return;
    }
    if (state == MG_STATE_BAL_PRE_REST || state == MG_STATE_BAL_POST_REST) {
      bal_log("0xB0E4 rest counter not available (%s): using the clock", why);
      bal_restdid = BAL_RESTDID_UNUSABLE;
      bal_did_absent = true;
      if (state == MG_STATE_BAL_PRE_REST) {
        bal_send_pre_clock(state);
      } else {
        bal_send_post_b064(state);
      }
      return;
    }
    bal_step_failed(state, why);
    return;
  }

  switch (state) {
    case MG_STATE_BAL_START:
      bal_restdid_fresh = false;
      bal_restdid_prereset_s = 0;
      bal_log("reset sequence (%s): sending 10 03", bal_reset_kind == BAL_KIND_HEADSTART
                                                        ? "first reset"
                                                        : (bal_reset_kind == BAL_KIND_FINAL ? "final" : "loop"));
      if (!send_sequence_message(MG_STATE_BAL_DIAG, SID::DiagnosticSessionControl, (const uint8_t*)"\x03", 1,
                                 BAL_UDS_TIMEOUT, 2)) {
        bal_step_failed(state, "couldn't send 10 03");
      }
      break;

    case MG_STATE_BAL_DIAG:
      if (!send_sequence_message(MG_STATE_BAL_PRE_B064, SID::ReadDataByIdentifier, (const uint8_t*)"\xB0\x64", 2,
                                 BAL_UDS_TIMEOUT, 2)) {
        bal_step_failed(state, "couldn't send the 0xB064 read");
      }
      break;

    case MG_STATE_BAL_PRE_B064:
      if (len >= 7 && data[1] == 0xB0 && data[2] == 0x64) {
        bal_b064_prereset =
            ((uint32_t)data[3] << 24) | ((uint32_t)data[4] << 16) | ((uint32_t)data[5] << 8) | (uint32_t)data[6];
      } else {
        bal_log("0xB064 reply malformed (len %u)", len);
      }
      bal_send_after_b064(state);
      break;

    case MG_STATE_BAL_PRE_REST:
      bal_handle_rest_counter(state, data, len, now);
      if (!bal_phase_active()) {
        bal_seq_running = false;
        return;
      }
      bal_send_pre_clock(state);
      break;

    case MG_STATE_BAL_PRE_CLOCK: {
      uint32_t clock = 0;
      if (len < 9 || data[1] != 0xB0 || data[2] != 0x6D || !bal_parse_clock(&data[3], &clock)) {
        bal_step_failed(state, "clock reply malformed");
        return;
      }
      bal_seq_clock = clock;
      bal_seq_clock_ms = now;
      if (data[3] == 18 && data[4] == 1 && data[5] == 1) {
        bal_log("WARNING: clock reads 2018-01-01, the BMU default; the RTC may have lost 12 V");
      }
      bal_after_clock_read(now);
      if (!bal_phase_active()) {
        return;
      }
      // Send the reset straight after the clock read, so R is "just before 11 01".
      ignore_can_errors_for(can_interface, BAL_IGNORE_CAN_ERRORS_MS);
      bal_gap_since_reset = false;
      bal_reset_sent_ms = now;
      if (!send_sequence_message(MG_STATE_BAL_RESET, SID::ECUReset, (const uint8_t*)"\x01", 1, BAL_UDS_TIMEOUT_RESET,
                                 0)) {
        bal_reset_sent_ms = 0;
        bal_step_failed(state, "couldn't send 11 01");
      }
      break;
    }

    case MG_STATE_BAL_RESET:
      bal_log("51 01 received %lu ms after 11 01", (unsigned long)bal_since(now, bal_reset_sent_ms));
      bal_after_reset_reply(now, true);
      break;

    case MG_STATE_BAL_POST_START:
      bal_restdid_fresh = false;
      if (!send_sequence_message(MG_STATE_BAL_POST_CLOCK, SID::ReadDataByIdentifier, (const uint8_t*)"\xB0\x6D", 2,
                                 BAL_UDS_TIMEOUT, 3)) {
        bal_step_failed(state, "couldn't send the post-boot clock read");
      }
      break;

    case MG_STATE_BAL_POST_CLOCK: {
      uint32_t clock = 0;
      if (len >= 9 && data[1] == 0xB0 && data[2] == 0x6D && bal_parse_clock(&data[3], &clock)) {
        bal_postboot_clock = clock;
        bal_last_clock = clock;
        bal_last_clock_ms = now;
        char buf[40];
        bal_format_clock(clock, buf, sizeof(buf));
        bal_log("boot %u: clock %s (R + %ld s)", bal_boot_count, buf, (long)clock - (long)bal_R);
        if (clock + 2 < bal_R) {
          bal_restart_count++;
          bal_T0 = 0;
          bal_seq_running = false;
          bal_postboot_due_ms = 0;
          bal_log("clock went BACKWARDS across the reset (12 V lost?). Rest is invalid; starting over");
          bal_begin_reset(BAL_KIND_HEADSTART);
          return;
        }
      } else {
        bal_log("post-boot clock reply malformed (len %u)", len);
      }
      if (bal_did_absent) {
        bal_send_post_b064(state);
      } else if (!send_sequence_message(MG_STATE_BAL_POST_REST, SID::ReadDataByIdentifier, (const uint8_t*)"\xB0\xE4",
                                        2, BAL_UDS_TIMEOUT, 2)) {
        bal_step_failed(state, "couldn't send the post-boot 0xB0E4 read");
      }
      break;
    }

    case MG_STATE_BAL_POST_REST:
      bal_handle_rest_counter(state, data, len, now);
      bal_check_rest_after_boot();
      bal_check_level();
      if (!bal_phase_active()) {
        bal_seq_running = false;
        return;
      }
      bal_send_post_b064(state);
      break;

    case MG_STATE_BAL_POST_B064:
      bal_seq_running = false;
      bal_postboot_due_ms = 0;
      if (len >= 7 && data[1] == 0xB0 && data[2] == 0x64) {
        bal_b064_postboot =
            ((uint32_t)data[3] << 24) | ((uint32_t)data[4] << 16) | ((uint32_t)data[5] << 8) | (uint32_t)data[6];
        if (bal_boot_count > 0) {
          BalBoot& b = bal_boots[(bal_boot_head + BAL_BOOT_HISTORY - 1) % BAL_BOOT_HISTORY];
          if (b.n == bal_boot_count) {
            b.b064_post = bal_b064_postboot;
          }
        }
        bal_log("boot %u: 0xB064 running time %lu s (before reset: %lu s, diff %ld s)", bal_boot_count,
                (unsigned long)bal_b064_postboot, (unsigned long)bal_b064_prereset,
                (long)bal_b064_postboot - (long)bal_b064_prereset);
      }
      break;
  }
}

// The next step after the 0xB064 read: 0xB0E4 unless the BMU doesn't have it, then the clock.
bool MgGen1Battery::bal_send_after_b064(uint16_t failed_state) {
  if (bal_did_absent) {
    return bal_send_pre_clock(failed_state);
  }
  if (!send_sequence_message(MG_STATE_BAL_PRE_REST, SID::ReadDataByIdentifier, (const uint8_t*)"\xB0\xE4", 2,
                             BAL_UDS_TIMEOUT, 2)) {
    bal_step_failed(failed_state, "couldn't send the 0xB0E4 read");
    return false;
  }
  return true;
}

bool MgGen1Battery::bal_send_pre_clock(uint16_t failed_state) {
  if (!send_sequence_message(MG_STATE_BAL_PRE_CLOCK, SID::ReadDataByIdentifier, (const uint8_t*)"\xB0\x6D", 2,
                             BAL_UDS_TIMEOUT, 2)) {
    bal_step_failed(failed_state, "couldn't send the clock read");
    return false;
  }
  return true;
}

bool MgGen1Battery::bal_send_post_b064(uint16_t failed_state) {
  if (!send_sequence_message(MG_STATE_BAL_POST_B064, SID::ReadDataByIdentifier, (const uint8_t*)"\xB0\x64", 2,
                             BAL_UDS_TIMEOUT, 3)) {
    bal_step_failed(failed_state, "couldn't send the post-boot 0xB064 read");
    return false;
  }
  return true;
}

// ---- The BMU's rest counter (0xB0E4) ----

// Stores a reading, and decides from the first two in one boot whether the DID really counts seconds.
void MgGen1Battery::bal_handle_rest_counter(uint16_t state, const uint8_t* data, uint16_t len, unsigned long now) {
  if (len < 7 || data[1] != 0xB0 || data[2] != 0xE4) {
    bal_log("0xB0E4 reply malformed (len %u): using the clock", len);
    bal_restdid = BAL_RESTDID_UNUSABLE;
    bal_did_absent = true;
    return;
  }
  if (len >= 9 && data[7] <= 100 && data[8] <= data[7]) {
    bal_soc_max = data[7];
    bal_soc_min = data[8];
  } else {
    bal_soc_max = bal_soc_min = 0xFF;
  }
  if (bal_restdid == BAL_RESTDID_UNUSABLE) {
    return;  // Only the SOCs are of use
  }
  if (state == MG_STATE_BAL_PRE_REST && bal_closed_this_boot) {
    // The live value reads 0 once current has flowed, even though the stored rest is intact. The
    // read after the reset tells the truth.
    return;
  }
  const uint32_t v = ((uint32_t)data[3] << 24) | ((uint32_t)data[4] << 16) | ((uint32_t)data[5] << 8) | data[6];
  bal_restdid_s = v;
  bal_restdid_ms = now;
  bal_restdid_fresh = true;
  if (state == MG_STATE_BAL_POST_REST) {
    bal_restdid_boot_s = v;
    bal_restdid_boot_ms = now;
    return;
  }
  bal_restdid_prereset_s = v;
  if (bal_restdid_boot_ms == 0 || bal_since(now, bal_restdid_boot_ms) < BAL_RESTDID_MIN_SPAN_MS) {
    return;  // Nothing to compare with; keep what we know
  }
  const int32_t counted = (int32_t)(v - bal_restdid_boot_s);
  const int32_t elapsed = (int32_t)((bal_since(now, bal_restdid_boot_ms) + 500) / 1000);
  const bool ok = v <= BAL_RESTDID_MAX_S && abs(counted - elapsed) <= BAL_RESTDID_TOLERANCE_S;
  if (!ok && bal_restdid == BAL_RESTDID_COUNTS && counted < elapsed) {
    // It has already shown that it counts, so this is the rest rolling back, not a different DID.
    // bal_after_clock_read() moves T0 to match.
    bal_rest_lost(bal_restdid_boot_s + elapsed, v, "during the boot");
    return;
  }
  if (ok && bal_restdid != BAL_RESTDID_COUNTS) {
    bal_log("0xB0E4 counts seconds (+%ld in %ld s): using it as the rest time", (long)counted, (long)elapsed);
  } else if (!ok) {
    bal_log("0xB0E4 isn't a rest counter (%lu, %+ld in %ld s): using the clock", (unsigned long)v, (long)counted,
            (long)elapsed);
  }
  bal_restdid = ok ? BAL_RESTDID_COUNTS : BAL_RESTDID_UNUSABLE;
}

// Sets T0 from the rest counter and a clock read straight after it, so that everything based on T0
// (target, schedule, page) follows the BMU's own figure.
void MgGen1Battery::bal_anchor_T0(uint32_t clock, const char* when) {
  const uint32_t t0 = clock - bal_restdid_s + BAL_HEADSTART_T0_OFFSET_S;
  const long moved = (long)t0 - (long)bal_T0;
  if (bal_T0 == 0 || labs(moved) > 10) {
    bal_log("BMU rest counter %lu s (%s): T0 moved by %ld s", (unsigned long)bal_restdid_s, when,
            bal_T0 == 0 ? 0L : moved);
  }
  bal_T0 = t0;
}

// The rest rolled back. Carries on from the BMU's lower figure, unless it has happened too often.
// Returns false if that ended the run.
bool MgGen1Battery::bal_rest_lost(uint32_t from_s, uint32_t to_s, const char* when) {
  bal_rest_lost_count++;
  bal_log("rest rolled back %s: %lu -> %lu s (rollback %u; stops at %u)", when, (unsigned long)from_s,
          (unsigned long)to_s, bal_rest_lost_count, BAL_MAX_REST_LOST);
  if (bal_probe_lost_count >= BAL_MAX_PROBE_LOST) {
    bal_set_phase(BAL_ERROR, "the rest is lost after every brief close; not trying again");
    return false;
  }
  if (bal_rest_lost_count >= BAL_MAX_REST_LOST) {
    bal_set_phase(BAL_ERROR, "the BMU's rest time keeps restarting (no valid stored time?)");
    return false;
  }
  return true;
}

// After a reset, with the counter read early in the new boot: did the rest survive?
void MgGen1Battery::bal_check_rest_after_boot() {
  if (bal_restdid != BAL_RESTDID_COUNTS || !bal_restdid_fresh || bal_postboot_clock == 0) {
    return;
  }
  // The clock was read just before the counter, so T0 can come out a second early; the 5 s covers it.
  bal_anchor_T0(bal_postboot_clock, "after the reset");

  // The first reset may follow a long boot whose uptime was included, so only judge the later ones.
  if (bal_probe_check_s != 0) {
    // First read since a failed probe. There was no usable read before the reset (see
    // bal_handle_rest_counter()), so compare with the rest the probe started from.
    const uint32_t before = bal_probe_check_s;
    bal_probe_check_s = 0;
    if (bal_restdid_s + BAL_PROBE_LOST_TOLERANCE_S < before) {
      bal_probe_lost_count++;
      if (!bal_rest_lost(before, bal_restdid_s, "after the brief close")) {
        return;
      }
    } else {
      bal_log("the rest survived the brief close (%lu -> %lu s)", (unsigned long)before, (unsigned long)bal_restdid_s);
    }
  } else if (bal_boot_kind != BAL_KIND_HEADSTART && bal_restdid_prereset_s != 0 &&
             bal_restdid_s + 10 < bal_restdid_prereset_s) {
    if (!bal_rest_lost(bal_restdid_prereset_s, bal_restdid_s, "at the reset")) {
      return;
    }
  }

  if (bal_phase == BAL_FINAL_HOLD && bal_postboot_clock < bal_T0 + bal_rest_required_s) {
    bal_boot_kind = BAL_KIND_LOOP;
    bal_schedule_next_loop_reset();
    bal_set_phase(BAL_LOOP_WAIT, "the BMU says the rest is still too short; looping on instead of closing");
  } else if (bal_phase == BAL_LOOP_WAIT) {
    bal_schedule_next_loop_reset();
  }
}

// Final boot, contactors still open: if the BMU's own cell SOCs are within 2% (whole %, truncated, so
// under its 3% threshold) there's nothing to balance and no need to close. Only with a proven rest
// counter: the SOCs are a running estimate until the pack has rested, and on the MG5 they settle
// more slowly than its 30 min limit. For NMC the cell voltages must agree.
void MgGen1Battery::bal_check_level() {
  if (bal_phase != BAL_FINAL_HOLD || bal_restdid != BAL_RESTDID_COUNTS || !bal_restdid_fresh || bal_soc_max == 0xFF ||
      bal_soc_max - bal_soc_min > 2) {
    return;
  }
  const int spread =
      (int)datalayer_battery->status.cell_max_voltage_mV - (int)datalayer_battery->status.cell_min_voltage_mV;
  if (datalayer_battery->info.chemistry != LFP && spread >= 30) {
    bal_log("BMU cell SOCs %u/%u%% look level but the cells are %d mV apart: trying anyway", bal_soc_max, bal_soc_min,
            spread);
    return;
  }
  char why[80];
  snprintf(why, sizeof(why), "already balanced: BMU cell SOCs %u%% / %u%%, %d mV apart", bal_soc_max, bal_soc_min,
           spread);
  bal_set_phase(BAL_LEVEL, why);
}

void MgGen1Battery::bal_record_try(unsigned long now, uint8_t cells) {
  if (bal_try_count >= BAL_MAX_TRIES) {
    memmove(&bal_tries[0], &bal_tries[1], sizeof(BalTry) * (BAL_MAX_TRIES - 1));
    bal_try_count = BAL_MAX_TRIES - 1;
  }
  BalTry& t = bal_tries[bal_try_count++];
  t.rest_s = bal_final_rest_s();
  t.closed_ms = bal_since(now, bal_closed_ms);
  t.run_s = bal_since(now, bal_started_ms) / 1000;
  t.cells = cells;
  t.temp_dC = INT16_MIN;
  if (bal_temps_valid_ms != 0 && bal_since(now, bal_temps_valid_ms) <= BAL_TEMP_STALE_MS) {
    t.temp_dC = (int16_t)(((int32_t)datalayer_battery->status.temperature_min_dC +
                           datalayer_battery->status.temperature_max_dC) /
                          2);
  }
}

uint32_t MgGen1Battery::bal_run_limit_s() const {
  const uint32_t needed = bal_rest_required_s + BAL_RUN_MARGIN_S;
  return needed > BAL_RUN_MAX_S ? needed : BAL_RUN_MAX_S;
}

// The contactors closed but the BMU selected no cells. Leaves CONFIRMING one way or another; the
// phases that hold the contactors open take effect on the next 0x08A (10 ms).
void MgGen1Battery::bal_probe_failed(unsigned long now) {
  const uint32_t rest = bal_final_rest_s();
  const uint32_t step = bal_rest_depends_on_temp() ? BAL_PROBE_STEP_S : BAL_PROBE_STEP_NMC_S;
  const uint32_t max_rest = bal_rest_depends_on_temp() ? BAL_PROBE_MAX_REST_S : BAL_PROBE_MAX_REST_NMC_S;
  char why[96];
  bal_last_close_ms = bal_since(now, bal_closed_ms);
  bal_record_try(now, 0);
  bal_probe_count++;
  if (bal_fault_level != 0xFF && bal_fault_level > 1) {
    snprintf(why, sizeof(why), "no cells selected, and fault level %u blocks balancing", bal_fault_level);
    bal_set_phase(BAL_FAILED, why);
  } else if (bal_since(now, bal_R_ms) >= BAL_PROBE_RETRY_WINDOW_MS) {
    bal_set_phase(BAL_FAILED, "0x293 shows no cells selected after closing (too late to retry)");
  } else if (rest >= max_rest) {
    snprintf(why, sizeof(why), "no cells selected after %lu min of rest: already balanced, or something is blocking it",
             (unsigned long)(rest / 60));
    bal_set_phase(BAL_FAILED, why);
  } else {
    // Each try comes a little after its target, so without the cap the one at the maximum would be skipped.
    bal_rest_floor_s = rest + step < max_rest ? rest + step : max_rest;
    snprintf(why, sizeof(why), "no cells selected at %lu min; opening, next try at %lu min", (unsigned long)(rest / 60),
             (unsigned long)(bal_rest_floor_s / 60));
    bal_probe_check_s = rest;
    bal_set_phase(BAL_OPENING, why);
  }
  // After the phase change, so that logging doesn't delay the opening.
  bal_log("probe %u: closed %lu ms, 0x293 = %02X %02X %02X %02X %02X %02X %02X %02X, fault level %u", bal_probe_count,
          (unsigned long)bal_last_close_ms, bal_293_raw[0], bal_293_raw[1], bal_293_raw[2], bal_293_raw[3],
          bal_293_raw[4], bal_293_raw[5], bal_293_raw[6], bal_293_raw[7], bal_fault_level);
}

void MgGen1Battery::bal_on_timeout(uint16_t state) {
  if (!bal_phase_active()) {
    bal_seq_running = false;
    return;
  }
  const unsigned long now = millis();
  if (state == MG_STATE_BAL_RESET) {
    const bool silent_now = bal_last_bmu_frame_ms != 0 && bal_since(now, bal_last_bmu_frame_ms) > BAL_FRAME_GAP_MS;
    if (bal_gap_since_reset || silent_now) {
      bal_log("no 51 01, but the BMU went silent after 11 01: assuming it reset");
      bal_after_reset_reply(now, false);
      return;
    }
    bal_reset_sent_ms = 0;
  }
  if (state == MG_STATE_BAL_PRE_REST || state == MG_STATE_BAL_POST_REST) {
    // Optional read: a BMU without this DID may just not answer.
    if (bal_restdid != BAL_RESTDID_COUNTS) {
      bal_log("no answer to 0xB0E4: using the clock");
      bal_restdid = BAL_RESTDID_UNUSABLE;
      bal_did_absent = true;
    }
    if (state == MG_STATE_BAL_PRE_REST) {
      bal_send_pre_clock(state);
    } else {
      bal_send_post_b064(state);
    }
    return;
  }
  bal_step_failed(state, "timeout");
}

// Called with the clock (R candidate) read just before sending 11 01. Validates the clock and
// decides whether this reset is the first one, a loop reset, or the final one.
void MgGen1Battery::bal_after_clock_read(unsigned long now) {
  const uint32_t R = bal_seq_clock;
  char buf[40];
  bal_format_clock(R, buf, sizeof(buf));

  // A clock that jumped back means the RTC lost power: the stored stamp is meaningless.
  if (bal_last_clock != 0) {
    const uint32_t expected = bal_last_clock + (uint32_t)(bal_since(now, bal_last_clock_ms) / 1000);
    if (R + 5 < expected) {
      bal_restart_count++;
      bal_log("clock %s is %lu s BEHIND the expected value: RTC lost power? Restarting with a new first reset", buf,
              (unsigned long)(expected - R));
      bal_T0 = 0;
      bal_reset_kind = BAL_KIND_HEADSTART;
      bal_phase = BAL_HEADSTART_RESET;
      snprintf(bal_status, sizeof(bal_status), "restarting after a clock jump");
    }
  }
  bal_last_clock = R;
  bal_last_clock_ms = now;

  if (bal_reset_kind == BAL_KIND_HEADSTART) {
    bal_log("R0 = %s; T0 will be R0 + %u s", buf, (unsigned)BAL_HEADSTART_T0_OFFSET_S);
    return;
  }

  // Did the current boot live long enough to write a new stamp? R_ms is earlier than the
  // real boot, so this errs on the side of assuming it did.
  bool late = false;
  if (bal_R_ms != 0) {
    const uint32_t lived_s = (uint32_t)(bal_since(now, bal_R_ms) / 1000);
    const uint32_t limit = bal_boot_kind == BAL_KIND_HEADSTART ? BAL_HEADSTART_STAMP_WRITE_S : BAL_STAMP_WRITE_S;
    if (lived_s >= limit) {
      bal_restart_count++;
      bal_log("LATE: this boot has run %lu s since R (limit %lu): the stamp may have moved. T0 := %s",
              (unsigned long)lived_s, (unsigned long)limit, buf);
      bal_T0 = R;
      late = true;
    }
  }

  // The BMU's own figure beats ours. Not after a late reset: the counter runs on from boot, so it
  // wouldn't show a moved stamp until the next one (bal_check_rest_after_boot() picks that up).
  if (!late && !bal_closed_this_boot && bal_restdid == BAL_RESTDID_COUNTS && bal_restdid_fresh) {
    bal_anchor_T0(R, "before the reset");
  }

  if (bal_T0 == 0) {
    // Shouldn't happen (T0 is set by the first reset), but be safe.
    bal_T0 = R;
    bal_log("no T0 yet, T0 := R = %s", buf);
  }

  bal_update_required_rest(now);
  const uint32_t target = bal_T0 + bal_rest_required_s;
  if (R >= target) {
    bal_reset_kind = BAL_KIND_FINAL;
    bal_phase = BAL_FINAL_RESET;
    snprintf(bal_status, sizeof(bal_status), "final reset (rest >= %lu s)", (unsigned long)(R - bal_T0));
    bal_log("R = %s is T0 + %lu s >= T0 + %lu: this is the FINAL reset", buf, (unsigned long)(R - bal_T0),
            (unsigned long)bal_rest_required_s);
  } else {
    bal_log("R = %s, rest so far %lu s, %lu s to go", buf, (unsigned long)(R - bal_T0), (unsigned long)(target - R));
  }
}

void MgGen1Battery::bal_after_reset_reply(unsigned long now, bool confirmed_by_reply) {
  bal_seq_running = false;
  bal_consecutive_failures = 0;
  bal_boot_count++;

  const uint32_t lived_ms = bal_R_ms != 0 ? (uint32_t)(bal_seq_clock_ms - bal_R_ms) : 0;
  bal_R = bal_seq_clock;
  bal_R_ms = bal_seq_clock_ms;
  bal_reset_reply_ms = now;
  bal_postboot_due_ms = now + BAL_POSTBOOT_DELAY_MS;
  bal_b064_postboot = 0;
  bal_postboot_clock = 0;
  bal_boot_kind = bal_reset_kind;
  bal_restdid_boot_ms = 0;
  bal_closed_this_boot = false;

  BalBoot& b = bal_boots[bal_boot_head];
  b.n = bal_boot_count;
  b.kind = bal_reset_kind;
  b.R = bal_R;
  b.b064_pre = bal_b064_prereset;
  b.b064_post = 0;
  b.gap_ms = bal_gap_since_reset ? bal_last_gap_ms : 0;
  b.lived_ms = lived_ms;
  bal_boot_head = (bal_boot_head + 1) % BAL_BOOT_HISTORY;

  // Keep UDS quiet while the BMU reboots (it answers again from ~1.1 s).
  pause_uds(BAL_POST_RESET_UDS_PAUSE, UdsPriority::Sequence);

  char why[80];
  switch (bal_reset_kind) {
    case BAL_KIND_HEADSTART:
      bal_T0 = bal_R + BAL_HEADSTART_T0_OFFSET_S;
      bal_next_reset_ms = bal_R_ms + BAL_HEADSTART_RESET_AFTER_S * 1000UL;
      snprintf(why, sizeof(why), "boot %u (first)%s; next reset in %u s", bal_boot_count,
               confirmed_by_reply ? "" : " [inferred]", (unsigned)BAL_HEADSTART_RESET_AFTER_S);
      bal_set_phase(BAL_HEADSTART_WAIT, why);
      break;
    case BAL_KIND_LOOP:
      bal_schedule_next_loop_reset();
      snprintf(why, sizeof(why), "boot %u (loop)%s; next reset in %lu s", bal_boot_count,
               confirmed_by_reply ? "" : " [inferred]", (unsigned long)((bal_next_reset_ms - bal_R_ms) / 1000));
      bal_set_phase(BAL_LOOP_WAIT, why);
      break;
    case BAL_KIND_FINAL:
      bal_next_reset_ms = 0;
      snprintf(why, sizeof(why), "boot %u (FINAL, rest ~%lu s)%s; holding open for the evaluation", bal_boot_count,
               (unsigned long)(bal_R - bal_T0), confirmed_by_reply ? "" : " [inferred]");
      bal_set_phase(BAL_FINAL_HOLD, why);
      break;
  }
}

// The LFP and ZS firmwares choose the rest from the pack temperature; the MG5 NMC one uses a fixed 30 min.
bool MgGen1Battery::bal_rest_depends_on_temp() const {
  return datalayer_battery->info.chemistry == LFP || batteryType == BATTERY_TYPE_MG_ZS_44_NMC;
}

uint32_t MgGen1Battery::bal_required_rest_s(unsigned long now, int16_t* temp_dC) const {
  *temp_dC = INT16_MIN;
  if (!bal_rest_depends_on_temp()) {
    return BAL_REST_REQUIRED_NMC_S;
  }
  if (bal_temps_valid_ms == 0 || bal_since(now, bal_temps_valid_ms) > BAL_TEMP_STALE_MS) {
    return 850 * 60;
  }
  const int16_t t =
      (int16_t)(((int32_t)datalayer_battery->status.temperature_min_dC + datalayer_battery->status.temperature_max_dC) /
                2);
  *temp_dC = t;
  const int16_t te = t - BAL_REST_TEMP_MARGIN_DC;
  if (te >= 200) {
    return 60 * 60;
  } else if (te >= 0) {
    return 120 * 60;
  } else if (te >= -100) {
    return 180 * 60;
  }
  return 360 * 60;
}

// Picks the rest requirement for the coming boot. Called before each reset decision. The BMU only
// looks at the temperature at the final wake, so the latest reading is the one that counts: if the
// pack has cooled, the target moves out and the loop carries on; if it has warmed, it moves in.
void MgGen1Battery::bal_update_required_rest(unsigned long now) {
  int16_t t;
  uint32_t req = bal_required_rest_s(now, &t);
  if (req < bal_rest_floor_s) {
    req = bal_rest_floor_s;  // A probe at less than this showed 0 cells
  }
  if (req != bal_rest_required_s) {
    if (t == INT16_MIN) {
      bal_log("required rest %lu -> %lu min (%s)", (unsigned long)(bal_rest_required_s / 60), (unsigned long)(req / 60),
              bal_rest_depends_on_temp() ? "LFP/ZS, no valid temperature" : "fixed for this pack");
    } else {
      bal_log("required rest %lu -> %lu min (LFP/ZS, pack T %d.%d C; %d.%d C with margin)",
              (unsigned long)(bal_rest_required_s / 60), (unsigned long)(req / 60), t / 10, abs(t % 10),
              (t - BAL_REST_TEMP_MARGIN_DC) / 10, abs((t - BAL_REST_TEMP_MARGIN_DC) % 10));
    }
  }
  bal_rest_required_s = req;
  bal_rest_temp_dC = t;
}

void MgGen1Battery::bal_schedule_next_loop_reset() {
  const uint32_t target = bal_T0 + bal_rest_required_s;
  uint32_t interval = BAL_LOOP_INTERVAL_S;
  if (target > bal_R && target - bal_R + BAL_TARGET_SLACK_S < interval) {
    // Land the next reset just after the clock reaches the target, rather than up to 100 s late.
    interval = target - bal_R + BAL_TARGET_SLACK_S;
  }
  bal_next_reset_ms = bal_R_ms + interval * 1000UL;
}

// ---- The state machine (called from transmit_can) ----

void MgGen1Battery::balancing_tick(unsigned long now) {
  if (bal_since(now, bal_last_tick_ms) <
      ((bal_phase == BAL_CLOSING || bal_phase == BAL_CONFIRMING) ? BAL_FAST_TICK_MS : 100)) {
    return;
  }
  bal_last_tick_ms = now;

  if (bal_stop_requested) {
    bal_stop_requested = false;
    bal_start_requested = false;
    if (bal_phase_active()) {
      bal_seq_running = false;
      bal_next_reset_ms = 0;
      bal_postboot_due_ms = 0;
      bal_set_phase(BAL_STOPPED, "stopped by the user");
    }
    return;
  }

  if (bal_start_requested) {
    bal_start_requested = false;
    if (bal_phase_active()) {
      bal_log("start requested, but already running (%s)", bal_phase_name(bal_phase));
    } else {
      bal_log_count = 0;
      bal_log_head = 0;
      bal_boot_head = 0;
      memset(bal_boots, 0, sizeof(bal_boots));
      bal_T0 = 0;
      bal_R = 0;
      bal_R_ms = 0;
      bal_last_clock = 0;
      bal_last_clock_ms = 0;
      bal_next_reset_ms = 0;
      bal_reset_sent_ms = 0;
      bal_reset_reply_ms = 0;
      bal_postboot_due_ms = 0;
      bal_seq_running = false;
      bal_consecutive_failures = 0;
      bal_boot_count = 0;
      bal_restart_count = 0;
      bal_b064_prereset = 0;
      bal_b064_postboot = 0;
      bal_restdid = BAL_RESTDID_UNKNOWN;
      bal_restdid_s = 0;
      bal_restdid_ms = 0;
      bal_restdid_boot_ms = 0;
      bal_restdid_prereset_s = 0;
      bal_restdid_fresh = false;
      bal_rest_lost_count = 0;
      bal_probe_lost_count = 0;
      bal_probe_check_s = 0;
      bal_try_count = 0;
      bal_did_absent = false;
      bal_soc_max = bal_soc_min = 0xFF;
      bal_probe_count = 0;
      bal_rest_floor_s = 0;
      bal_closed_this_boot = false;
      bal_last_close_ms = 0;
      bal_closed_ms = 0;
      bal_open_ok_since_ms = 0;
      bal_cells_at_start = 0;
      bal_completed_latched = false;
      bal_started_ms = now;
      bal_phase = BAL_IDLE;
      bal_rest_required_s = 0;  // so the first update logs it
      bal_update_required_rest(now);
      bal_log("started. Spread %d mV, current %d dA, SOC %u.%02u%%",
              (int)datalayer_battery->status.cell_max_voltage_mV - (int)datalayer_battery->status.cell_min_voltage_mV,
              (int)datalayer_battery->status.current_dA, soc / 100, soc % 100);
      bal_set_phase(BAL_OPENING, "holding the contactors open");
    }
  }

  if (!bal_phase_active()) {
    return;
  }

  // Overall time limit, but not while balancing, or closed or closing (that ends by itself shortly).
  if (bal_phase != BAL_BALANCING && bal_phase != BAL_CONFIRMING && bal_hv_state != 2 && bal_hv_state != 3 &&
      bal_since(now, bal_started_ms) / 1000 >= bal_run_limit_s()) {
    char why[64];
    snprintf(why, sizeof(why), "no balancing within the %lu min time limit", (unsigned long)(bal_run_limit_s() / 60));
    bal_seq_running = false;
    bal_next_reset_ms = 0;
    bal_postboot_due_ms = 0;
    bal_set_phase(BAL_ERROR, why);
    return;
  }

  // Sequence watchdog.
  if (bal_seq_running && bal_since(now, bal_seq_started_ms) > BAL_SEQ_WATCHDOG_MS) {
    bal_step_failed(bal_postboot_due_ms != 0 && bal_phase != BAL_HEADSTART_RESET && bal_phase != BAL_LOOP_RESET &&
                            bal_phase != BAL_FINAL_RESET
                        ? MG_STATE_BAL_POST_START
                        : MG_STATE_BAL_START,
                    "sequence stalled (watchdog)");
  }

  // Post-boot diagnostics read, in any phase that follows a reset.
  if (bal_postboot_due_ms != 0 && !bal_seq_running && (long)(now - bal_postboot_due_ms) >= 0 &&
      (bal_phase == BAL_HEADSTART_WAIT || bal_phase == BAL_LOOP_WAIT || bal_phase == BAL_FINAL_HOLD)) {
    if (start_sequence(MG_STATE_BAL_POST_START)) {
      bal_seq_running = true;
      bal_seq_started_ms = now;
    }
  }

  const bool bmu_297_fresh = bal_last_297_ms != 0 && bal_since(now, bal_last_297_ms) < 1000;

  switch (bal_phase) {
    case BAL_OPENING: {
      if (batteryType == 0) {
        snprintf(bal_status, sizeof(bal_status), "waiting for the battery to be identified (UDS address)");
      } else if (!bmu_297_fresh) {
        snprintf(bal_status, sizeof(bal_status), "waiting for 0x297 from the BMU");
      } else if (bal_hv_state == 3 || bal_contactor_status != 0) {
        snprintf(bal_status, sizeof(bal_status), "waiting for the BMU to open (HV %s, contactors %s)",
                 bal_hv_state_name(bal_hv_state), bal_contactor_status_name(bal_contactor_status));
        bal_open_ok_since_ms = 0;
      } else {
        if (bal_open_ok_since_ms == 0) {
          bal_open_ok_since_ms = now;
        }
        snprintf(bal_status, sizeof(bal_status), "BMU reports open, settling");
        if (bal_since(now, bal_open_ok_since_ms) >= BAL_OPEN_SETTLE_MS) {
          bal_open_ok_since_ms = 0;
          if (bal_T0 != 0) {
            // After a failed probe: T0 is still valid.
            bal_begin_reset(BAL_KIND_LOOP);
          } else {
            bal_begin_reset(BAL_KIND_HEADSTART);
          }
          break;
        }
      }
      if (bal_since(now, bal_phase_since_ms) > BAL_OPEN_TIMEOUT_MS) {
        bal_set_phase(BAL_ERROR, "the contactors didn't report open in time");
      }
      break;
    }

    case BAL_HEADSTART_RESET:
    case BAL_LOOP_RESET:
    case BAL_FINAL_RESET:
      if (!bal_seq_running && (long)(now - bal_retry_at_ms) >= 0) {
        if (start_sequence(MG_STATE_BAL_START)) {
          bal_seq_running = true;
          bal_seq_started_ms = now;
        } else {
          bal_retry_at_ms = now + 100;  // another sequence is queued; try again shortly
        }
      }
      if (bal_R_ms != 0 && bal_boot_kind != BAL_KIND_HEADSTART &&
          bal_since(now, bal_R_ms) > BAL_LOOP_DEADLINE_S * 1000UL && !bal_deadline_warned) {
        bal_deadline_warned = true;
        bal_log("WARNING: past the R + %u s soft deadline and the reset hasn't happened yet",
                (unsigned)BAL_LOOP_DEADLINE_S);
      }
      break;

    case BAL_HEADSTART_WAIT:
    case BAL_LOOP_WAIT:
      bal_deadline_warned = false;
      if (bal_next_reset_ms != 0 && !bal_seq_running && (long)(now - bal_next_reset_ms) >= 0) {
        bal_begin_reset(BAL_KIND_LOOP);
      }
      break;

    case BAL_FINAL_HOLD: {
      const bool reply_ok = bal_since(now, bal_reset_reply_ms) >= BAL_FINAL_HOLD_AFTER_REPLY_MS;
      const bool frames_ok = bal_gap_since_reset
                                 ? (bal_frames_back_ms >= bal_reset_reply_ms &&
                                    bal_since(now, bal_frames_back_ms) >= BAL_FINAL_HOLD_AFTER_FRAMES_MS)
                                 : true;
      if (reply_ok && frames_ok && !bal_seq_running) {
        if (!bal_gap_since_reset) {
          bal_log("WARNING: no BMU silence (> %u ms) seen after the final reset; did it really reboot?",
                  (unsigned)BAL_FRAME_GAP_MS);
        }
        bal_closed_ms = 0;
        bal_set_phase(BAL_CLOSING, "evaluation window passed, releasing the hold");
      }
      break;
    }

    case BAL_CLOSING:
      if (bal_hv_state == 3) {
        bal_closed_ms = now;
        bal_closed_this_boot = true;
        bal_293_since_close = 0;
        bal_set_phase(BAL_CONFIRMING, "contactors closed (HV state 3)");
      } else if (bal_hv_state == 1 && bal_since(now, bal_R_ms) >= BAL_LOOP_INTERVAL_S * 1000UL) {
        // Still open (e.g. no permission from the inverter): reset before the stamp is rewritten at
        // 120 s, so the rest isn't lost while we wait. The next boot is a final one again.
        bal_begin_reset(BAL_KIND_LOOP);
      } else if (!datalayer.system.status.inverter_allows_contactor_closing) {
        snprintf(bal_status, sizeof(bal_status), "waiting: the inverter doesn't allow contactor closing");
        bal_phase_since_ms = now;  // no timeout while we're blocked on the inverter
      } else if (bal_since(now, bal_phase_since_ms) > BAL_CLOSE_TIMEOUT_MS) {
        bal_set_phase(BAL_FAILED, "contactors didn't close in time");
      } else {
        snprintf(bal_status, sizeof(bal_status), "waiting for close (HV %s)", bal_hv_state_name(bal_hv_state));
      }
      break;

    case BAL_CONFIRMING:
      if (bal_balancing_flag) {
        char why[96];
        bal_record_try(now, bal_cells_selected);
        snprintf(why, sizeof(why), "0x293: %u cells selected, %lu ms after closing, after %lu min of rest",
                 bal_cells_selected, (unsigned long)bal_since(now, bal_closed_ms),
                 (unsigned long)(bal_final_rest_s() / 60));
        bal_set_phase(BAL_BALANCING, why);
      } else if (bal_since(now, bal_closed_ms) >= BAL_CONFIRM_MAX_MS ||
                 (bal_since(now, bal_closed_ms) >= BAL_CONFIRM_MS && bal_293_since_close >= BAL_CONFIRM_MIN_FRAMES)) {
        bal_probe_failed(now);
      }
      break;

    case BAL_BALANCING:
      if (!bal_balancing_flag) {
        // Byte 2 bit 2 comes ~0.1 s before byte 1 drops; give the drop a moment to settle anyway.
        if (bal_since(now, bal_flag_changed_ms) >= BAL_END_SETTLE_MS) {
          char why[96];
          const unsigned long mins = bal_since(bal_flag_changed_ms, bal_balancing_since_ms) / 60000UL;
          if (bal_completed_latched) {
            snprintf(why, sizeof(why), "session completed after %lu min (%u cells)", mins, bal_cells_at_start);
            bal_set_phase(BAL_COMPLETED, why);
          } else {
            snprintf(why, sizeof(why), "balancing ended after %lu min without the completed bit (HV %s)", mins,
                     bal_hv_state_name(bal_hv_state));
            bal_set_phase(BAL_ABORTED, why);
          }
        } else {
          snprintf(bal_status, sizeof(bal_status), "0x293 cell count dropped to 0");
        }
      } else if (bal_hv_state != 3) {
        snprintf(bal_status, sizeof(bal_status), "WARNING: contactors no longer closed (HV %s)",
                 bal_hv_state_name(bal_hv_state));
      } else {
        snprintf(bal_status, sizeof(bal_status), "balancing: %u of %u cells still selected", bal_cells_selected,
                 bal_cells_at_start);
      }
      break;

    default:
      break;
  }
}

// ---- Diagnostics HTML ----

// Appends a span that JS turns into a live countdown to (now + secs).
static void bal_cd(String& s, long ms_from_now) {
  char b[64];
  snprintf(b, sizeof(b), "<span data-cd='%.1f'></span>", ms_from_now / 1000.0);
  s += b;
}
// Live count-up from (now - ms_ago).
static void bal_cu(String& s, unsigned long ms_ago) {
  char b[64];
  snprintf(b, sizeof(b), "<span data-cu='%.1f'></span>", ms_ago / 1000.0);
  s += b;
}

static void bal_row(String& s, const char* label, const String& value) {
  s += "<tr><td style='padding:2px 10px 2px 0;color:#aaa;vertical-align:top'>";
  s += label;
  s += "</td><td style='padding:2px 0'>";
  s += value;
  s += "</td></tr>";
}

static String bal_check(bool ok, const char* text) {
  String s = ok ? "<span style='color:#69f0ae'>&#10003;</span> " : "<span style='color:#ff8a80'>&#10007;</span> ";
  s += text;
  return s;
}

// "Rest needed" and "Tries" rows: what this run found out about how long the pack has to rest.
void MgGen1Battery::bal_rest_needed_html(String& s) {
  if (bal_try_count == 0) {
    return;
  }
  char buf[200];
  const BalTry& last = bal_tries[bal_try_count - 1];
  uint32_t too_short = 0;  // Longest rest that gave 0 cells
  for (uint8_t i = 0; i < bal_try_count; i++) {
    if (bal_tries[i].cells == 0 && bal_tries[i].rest_s > too_short) {
      too_short = bal_tries[i].rest_s;
    }
  }
  char temp[24] = "";
  if (last.temp_dC != INT16_MIN) {
    snprintf(temp, sizeof(temp), " at %s%d.%d C", last.temp_dC < 0 ? "-" : "", abs(last.temp_dC) / 10,
             abs(last.temp_dC) % 10);
  }
  const unsigned long mins = last.rest_s / 60;
  String v;
  if (last.cells == 0) {
    snprintf(buf, sizeof(buf), "not found: more than %lu min%s, or something else is blocking it", mins, temp);
  } else if (too_short != 0) {
    snprintf(buf, sizeof(buf), "<b style='color:#69f0ae'>between %lu and %lu min</b>%s",
             (unsigned long)(too_short / 60), mins, temp);
  } else {
    snprintf(buf, sizeof(buf), "<b style='color:#69f0ae'>%lu min was enough</b>%s (first rest tried; less might do)",
             mins, temp);
  }
  v += buf;
  if (last.cells != 0) {
    snprintf(buf, sizeof(buf), "; balancing began %lu h %02lu min after Start", (unsigned long)(last.run_s / 3600),
             (unsigned long)(last.run_s / 60 % 60));
    v += buf;
  }
  bal_row(s, "Rest needed", v);

  String t;
  for (uint8_t i = 0; i < bal_try_count; i++) {
    const BalTry& b = bal_tries[i];
    if (i != 0) {
      t += "<br>";
    }
    snprintf(buf, sizeof(buf), "%lu min rest: ", (unsigned long)(b.rest_s / 60));
    t += buf;
    if (b.cells != 0) {
      snprintf(buf, sizeof(buf), "balancing, %u cells selected", b.cells);
    } else {
      snprintf(buf, sizeof(buf), "0 cells selected, opened after %lu ms", (unsigned long)b.closed_ms);
    }
    t += buf;
  }
  bal_row(s, "Tries", t);
}

String MgGen1Battery::bal_get_html() {
  const unsigned long now = millis();
  String s;
  s.reserve(9000);
  char buf[400];
  char clk[40];
  const bool active = bal_phase_active();

  s += "<div id='mgbal' style='text-align:left;max-width:760px;margin:0 auto 16px;padding:10px 14px;"
       "border:1px solid #4a5a64;border-radius:8px'>";
  s += "<h4 style='margin:4px 0 8px;color:#27b06c'>&#9878; Balancing experiment (UDS reset loop)</h4>";

  // Phase
  const char* colour = (bal_phase == BAL_BALANCING || bal_phase == BAL_COMPLETED)                        ? "#69f0ae"
                       : (bal_phase == BAL_FAILED || bal_phase == BAL_ERROR || bal_phase == BAL_ABORTED) ? "#ff8a80"
                       : active                                                                          ? "#ffd54f"
                                                                                                         : "#bbb";
  snprintf(buf, sizeof(buf), "<p style='margin:4px 0'><b style='color:%s'>%s</b> &mdash; ", colour,
           bal_phase_name(bal_phase));
  s += buf;
  s += bal_status;
  s += " (for ";
  bal_cu(s, bal_phase_since_ms ? bal_since(now, bal_phase_since_ms) : 0);
  s += ")</p><p style='margin:4px 0;color:#aaa;font-size:90%'>";
  s += bal_phase_help(bal_phase);
  s += "</p>";

  s += "<table style='border-collapse:collapse;font-size:90%'>";

  if (bal_started_ms != 0) {
    String v;
    bal_cu(v, bal_since(now, bal_started_ms));
    v += " ago; boots (resets) done: " + String(bal_boot_count) + ", T0 restarts: " + String(bal_restart_count) +
         ", rest rollbacks: " + String(bal_rest_lost_count);
    if (active && bal_phase != BAL_BALANCING) {
      snprintf(buf, sizeof(buf), "; gives up after %lu h", (unsigned long)(bal_run_limit_s() / 3600));
      v += buf;
    }
    bal_row(s, "Run started", v);
  }
  bal_rest_needed_html(s);

  // Clock and rest
  if (bal_last_clock != 0) {
    const uint32_t est = bal_last_clock + (uint32_t)(bal_since(now, bal_last_clock_ms) / 1000);
    String v;
    snprintf(buf, sizeof(buf), "<span data-clk='%lu'></span> (estimated; last read ", (unsigned long)est);
    v += buf;
    bal_cu(v, bal_since(now, bal_last_clock_ms));
    v += " ago)";
    bal_row(s, "BMU clock (0xB06D)", v);
  }
  if (bal_T0 != 0) {
    bal_format_clock(bal_T0, clk, sizeof(clk));
    String v = clk;
    v += bal_restdid == BAL_RESTDID_COUNTS ? " <span style='color:#aaa'>(from the BMU's rest counter)</span>"
                                           : " <span style='color:#aaa'>(stored stamp is at or before this)</span>";
    bal_row(s, "T0", v);
    bal_format_clock(bal_T0 + bal_rest_required_s, clk, sizeof(clk));
    String tv = clk;
    if (bal_rest_depends_on_temp()) {
      if (bal_rest_temp_dC == INT16_MIN) {
        snprintf(buf, sizeof(buf), " <span style='color:#aaa'>(LFP/ZS, no valid temperature: %lu min)</span>",
                 (unsigned long)(bal_rest_required_s / 60));
      } else {
        snprintf(buf, sizeof(buf),
                 " <span style='color:#aaa'>(LFP/ZS at %d.%d C: %lu min; re-chosen before each reset)</span>",
                 bal_rest_temp_dC / 10, abs(bal_rest_temp_dC % 10), (unsigned long)(bal_rest_required_s / 60));
      }
      tv += buf;
    }
    snprintf(buf, sizeof(buf), "Target (T0 + %lu s)", (unsigned long)bal_rest_required_s);
    bal_row(s, buf, tv);

    if (bal_phase == BAL_FINAL_HOLD || bal_phase == BAL_CLOSING || bal_phase == BAL_CONFIRMING ||
        bal_phase == BAL_BALANCING || (!active && bal_R >= bal_T0 + bal_rest_required_s)) {
      snprintf(buf, sizeof(buf), "%lu s at the final boot (needs &gt; %lu s)", (unsigned long)(bal_R - bal_T0),
               (unsigned long)bal_rest_required_s);
      bal_row(s, "Rest", String(buf));
    } else if (active && bal_last_clock != 0) {
      const uint32_t est = bal_last_clock + (uint32_t)(bal_since(now, bal_last_clock_ms) / 1000);
      const long rest = (long)est - (long)bal_T0;
      String v;
      snprintf(buf, sizeof(buf),
               "<span data-rest='%ld' data-req='%lu'></span><div style='background:#333;border-radius:4px;"
               "height:10px;width:300px;max-width:100%%;margin-top:3px'><div data-bar='%ld' data-req='%lu' "
               "style='background:#27b06c;height:10px;border-radius:4px;width:0'></div></div>",
               rest, (unsigned long)bal_rest_required_s, rest, (unsigned long)bal_rest_required_s);
      v += buf;
      bal_row(s, "Rest accumulated (est.)", v);
      if (est < bal_T0 + bal_rest_required_s) {
        String w;
        bal_cd(w, (long)(bal_T0 + bal_rest_required_s - est) * 1000L);
        w += " <span style='color:#aaa'>(then one more reset, plus ~12 s evaluation hold)</span>";
        bal_row(s, "Target reached in", w);
      }
    }
  }

  // Current boot
  if (bal_R_ms != 0) {
    bal_format_clock(bal_R, clk, sizeof(clk));
    String v = clk;
    v += " (";
    bal_cu(v, bal_since(now, bal_R_ms));
    v += " ago)";
    bal_row(s, "Last reset R", v);
    if (bal_reset_reply_ms != 0) {
      String w;
      bal_cu(w, bal_since(now, bal_reset_reply_ms));
      w += " ago";
      if (bal_gap_since_reset) {
        snprintf(buf, sizeof(buf), "; BMU was silent for %lu ms, frames back ", (unsigned long)bal_last_gap_ms);
        w += buf;
        bal_cu(w, bal_since(now, bal_frames_back_ms));
        w += " ago";
      } else {
        snprintf(buf, sizeof(buf), "; <span style='color:#ffd54f'>no BMU silence (&gt; %lu ms) seen yet</span>",
                 (unsigned long)BAL_FRAME_GAP_MS);
        w += buf;
      }
      bal_row(s, "Reset reply (51 01)", w);
    }
    if (bal_phase == BAL_LOOP_WAIT || bal_phase == BAL_LOOP_RESET || bal_phase == BAL_HEADSTART_WAIT ||
        bal_phase == BAL_FINAL_RESET) {
      const bool hs = bal_boot_kind == BAL_KIND_HEADSTART;
      const uint32_t stamp_s = hs ? BAL_HEADSTART_STAMP_WRITE_S : BAL_STAMP_WRITE_S;
      String w;
      bal_cd(w, (long)(bal_R_ms + stamp_s * 1000UL) - (long)now);
      snprintf(buf, sizeof(buf), " <span style='color:#aaa'>(R%s + %lu s)</span>", hs ? "0" : "",
               (unsigned long)stamp_s);
      w += buf;
      bal_row(s, "Stamp-write deadline", w);
    }
  }
  if (bal_next_reset_ms != 0 && active) {
    String v;
    bal_cd(v, (long)(bal_next_reset_ms - now));
    bal_row(s, "Next reset in", v);
  }
  if (bal_phase == BAL_FINAL_HOLD) {
    String v;
    bal_cd(v, (long)(bal_reset_reply_ms + BAL_FINAL_HOLD_AFTER_REPLY_MS) - (long)now);
    v += " after the reply";
    if (bal_gap_since_reset) {
      v += ", ";
      bal_cd(v, (long)(bal_frames_back_ms + BAL_FINAL_HOLD_AFTER_FRAMES_MS) - (long)now);
      v += " after the frames came back";
    }
    bal_row(s, "Evaluation hold ends", v);
  }
  if (bal_phase == BAL_CONFIRMING) {
    String v;
    bal_cd(v, (long)(bal_closed_ms + BAL_CONFIRM_MS) - (long)now);
    bal_row(s, "Confirm timeout", v);
  }
  if (bal_postboot_clock != 0 || bal_b064_postboot != 0 || bal_b064_prereset != 0) {
    snprintf(buf, sizeof(buf), "before last reset %lu s, early in this boot %lu s", (unsigned long)bal_b064_prereset,
             (unsigned long)bal_b064_postboot);
    bal_row(s, "0xB064 running time", String(buf));
  }

  if (bal_restdid_ms != 0) {
    String v;
    snprintf(buf, sizeof(buf), "%lu s, read ", (unsigned long)bal_restdid_s);
    v += buf;
    bal_cu(v, bal_since(now, bal_restdid_ms));
    v += bal_restdid == BAL_RESTDID_COUNTS     ? " ago (counts seconds: in use)"
         : bal_restdid == BAL_RESTDID_UNUSABLE ? " ago (not a rest counter on this BMU: using the clock)"
                                               : " ago (not checked yet)";
    bal_row(s, "0xB0E4 rest counter", v);
  }

  // Live BMU status
  {
    String v;
    snprintf(buf, sizeof(buf), "HV state %u (%s), contactors %s, fault level %u%s, warning %X%s, HVIL %s", bal_hv_state,
             bal_hv_state_name(bal_hv_state), bal_contactor_status_name(bal_contactor_status), bal_fault_level,
             bal_fault_level != 0xFF && bal_fault_level > 1 ? " (&gt;1!)" : "", bal_warning,
             bal_warning == 0xE ? " (none)" : "", bal_hvil_ok ? "OK" : "not OK");
    v += buf;
    if (bal_last_297_ms != 0) {
      v += "; seen ";
      bal_cu(v, bal_since(now, bal_last_297_ms));
      v += " ago";
    }
    bal_row(s, "0x297", v);
  }
  if (bal_293_seen) {
    String v;
    if (bal_balancing_flag) {
      snprintf(buf, sizeof(buf), "<b style='color:#69f0ae'>balancing</b>: <b>%u</b> cells still selected",
               bal_cells_selected);
      v += buf;
      if (bal_cells_at_start != 0) {
        snprintf(buf, sizeof(buf), " (%u at start)", bal_cells_at_start);
        v += buf;
      }
      v += ", for ";
      bal_cu(v, bal_since(now, bal_balancing_since_ms));
    } else {
      v += "<b style='color:#bbb'>not balancing</b> (0 cells selected)";
      if (bal_cells_at_start != 0) {
        v += bal_completed_latched ? "; last session <b style='color:#69f0ae'>completed</b>"
                                   : "; last session <b style='color:#ff8a80'>aborted</b> (no completed bit)";
      }
      v += "; changed ";
      bal_cu(v, bal_since(now, bal_flag_changed_ms));
      v += " ago";
    }
    snprintf(buf, sizeof(buf),
             "<br><span style='color:#aaa'>byte 1 (cells) %02X, byte 2 %02X (bit 2 completed: %u), byte 3 %02X "
             "(bit 0 active: %u), 12 V = %u.%u V</span>",
             bal_293_raw[1], bal_293_raw[2], bal_completed_bit, bal_293_raw[3], bal_293_raw[3] & 1, bal_293_raw[0] / 10,
             bal_293_raw[0] % 10);
    v += buf;
    bal_row(s, "0x293", v);
  } else {
    bal_row(s, "0x293", "not seen");
  }
  if (bal_last_bmu_frame_ms != 0) {
    String v;
    bal_cu(v, bal_since(now, bal_last_bmu_frame_ms));
    v += " ago";
    if (bal_last_gap_ms != 0) {
      snprintf(buf, sizeof(buf), "; last silence %lu ms, ended ", (unsigned long)bal_last_gap_ms);
      v += buf;
      bal_cu(v, bal_since(now, bal_frames_back_ms));
      v += " ago";
    }
    bal_row(s, "Last BMU frame", v);
  }

  // Preconditions
  {
    const int spread =
        (int)datalayer_battery->status.cell_max_voltage_mV - (int)datalayer_battery->status.cell_min_voltage_mV;
    String v;
    if (datalayer_battery->info.chemistry == LFP) {
      // The LFP curve is flat at 35-50% and 70-95% SOC: there a 3% SOC spread is only a few mV and
      // the BMU's per-cell SOC can't resolve it. Spreads show up on the slopes (below ~30%, above 97%).
      snprintf(buf, sizeof(buf), "cell spread %d mV (LFP: needs 3%% SOC; only visible below ~30%% or above ~97%% SOC)",
               spread);
      v += bal_check(spread >= 10, buf);
    } else {
      snprintf(buf, sizeof(buf), "cell spread %d mV (&ge; ~30 mV / 3%% SOC)", spread);
      v += bal_check(spread >= 30, buf);
    }
    v += "<br>";
    snprintf(buf, sizeof(buf), "BMU SOC %u.%02u%% (&gt; 5%%)", soc / 100, soc % 100);
    v += bal_check(soc > 500, buf);
    v += "<br>";
    snprintf(buf, sizeof(buf), "fault level %u (&le; 1)", bal_fault_level);
    v += bal_check(bal_fault_level <= 1, buf);
    v += "<br>";
    snprintf(buf, sizeof(buf), "temperatures %d / %d dC", datalayer_battery->status.temperature_min_dC,
             datalayer_battery->status.temperature_max_dC);
    v += bal_check(true, buf);
    v += "<br>";
    // The rest the BMU saw at the final boot, or what the next boot would see if we're still looping.
    const bool at_final = bal_T0 != 0 && bal_boot_kind == BAL_KIND_FINAL && bal_R > bal_T0;
    if (at_final || (active && bal_T0 != 0 && bal_last_clock != 0)) {
      const uint32_t ref = at_final ? bal_R : bal_last_clock + (uint32_t)(bal_since(now, bal_last_clock_ms) / 1000);
      const uint32_t rest = ref > bal_T0 ? ref - bal_T0 : 0;
      snprintf(buf, sizeof(buf), "rest %lu min%s (&gt; %lu min; %s)", (unsigned long)(rest / 60),
               at_final ? " at the final boot" : " so far", (unsigned long)(bal_rest_required_s / 60),
               bal_restdid == BAL_RESTDID_COUNTS ? "from the BMU" : "estimated from the clock");
      v += bal_check(rest >= bal_rest_required_s, buf);
    } else {
      v += bal_check(false, "rest: not measured (starts with the first reset)");
    }
    if (bal_soc_max != 0xFF) {
      const int d = bal_soc_max - bal_soc_min;
      snprintf(buf, sizeof(buf), "BMU cell SOC %u%% max / %u%% min: %s (only reliable once rested)", bal_soc_max,
               bal_soc_min,
               d <= 2   ? "level"
               : d == 3 ? "borderline"
                        : "needs balancing");
      v += "<br>";
      v += bal_check(d >= 3, buf);
    }
    bal_row(s, "Preconditions", v);

    String c;
    c += bal_check(datalayer.system.status.inverter_allows_contactor_closing, "inverter allows closing");
    c += "<br>";
    c += bal_check(batteryType != 0, "battery identified");
    c += "<br>";
    c += bal_check(voltageValidTime > 0 && cellVoltageValidTime > 0, "pack/cell voltages fresh");
    c += "<br>";
    c += bal_check(allowed_contactor_closing == nullptr || *allowed_contactor_closing,
                   "multi-battery controller allows closing");
    c += "<br>";
    c += bal_check(!bal_holds_contactors_open(), "not held open by this experiment");
    bal_row(s, "Close conditions", c);
  }
  s += "</table>";

  // Boot history
  if (bal_boot_count > 0) {
    s += "<p style='margin:10px 0 4px'><b>Boots</b> (newest first)</p>"
         "<table style='border-collapse:collapse;font-size:85%'><tr style='color:#aaa'>"
         "<td style='padding:0 8px 0 0'>#</td><td style='padding:0 8px'>kind</td>"
         "<td style='padding:0 8px'>R (clock before 11 01)</td><td style='padding:0 8px'>prev boot lived</td>"
         "<td style='padding:0 8px'>silence</td><td style='padding:0 8px'>B064 pre / post</td></tr>";
    const uint8_t n = bal_boot_count < BAL_BOOT_HISTORY ? bal_boot_count : BAL_BOOT_HISTORY;
    for (uint8_t i = 0; i < n; i++) {
      const BalBoot& b = bal_boots[(bal_boot_head + BAL_BOOT_HISTORY - 1 - i) % BAL_BOOT_HISTORY];
      bal_format_clock(b.R, clk, sizeof(clk));
      snprintf(buf, sizeof(buf),
               "<tr><td style='padding:0 8px 0 0'>%u</td><td style='padding:0 8px'>%s</td>"
               "<td style='padding:0 8px'>%s</td><td style='padding:0 8px'>%.1f s</td>",
               b.n, b.kind == BAL_KIND_HEADSTART ? "first" : (b.kind == BAL_KIND_FINAL ? "FINAL" : "loop"), clk,
               b.lived_ms / 1000.0);
      s += buf;
      snprintf(buf, sizeof(buf), "<td style='padding:0 8px'>%lu ms</td><td style='padding:0 8px'>%lu / %lu</td></tr>",
               (unsigned long)b.gap_ms, (unsigned long)b.b064_pre, (unsigned long)b.b064_post);
      s += buf;
    }
    s += "</table>";
  }

  // Log
  if (bal_log_count > 0) {
    s += "<details open style='margin-top:10px'><summary>Log (newest last)</summary>"
         "<pre style='font-size:80%;white-space:pre-wrap;margin:4px 0;max-height:300px;overflow:auto'>";
    const uint8_t start = (bal_log_head + BAL_LOG_LINES - bal_log_count) % BAL_LOG_LINES;
    for (uint8_t i = 0; i < bal_log_count; i++) {
      const BalLogLine& l = bal_log_lines[(start + i) % BAL_LOG_LINES];
      snprintf(buf, sizeof(buf), "%8.1f  ", l.ms / 1000.0);
      s += buf;
      s += l.text;
      s += "\n";
    }
    s += "</pre></details>";
  }

  // Live timers, and an optional auto refresh while running.
  s += "<label style='font-size:85%;color:#aaa'><input type='checkbox' id='mgbalAuto'> auto-refresh every 10 s</label>"
       "<script>(function(){var t0=Date.now();"
       "function f(v){v=Math.floor(Math.abs(v));var h=Math.floor(v/3600),m=Math.floor(v/60)%60,x=v%60;"
       "return(h?h+':'+(m<10?'0':''):'')+m+':'+(x<10?'0':'')+x;}"
       "function c(v){return new Date(v*1000+946684800000).toISOString().replace('T',' ').substr(0,19);}"
       "function q(a,fn){var n=document.querySelectorAll('#mgbal ['+a+']');"
       "for(var i=0;i<n.length;i++){fn(n[i],parseFloat(n[i].getAttribute(a)));}}"
       "function u(){var e=(Date.now()-t0)/1000;"
       "q('data-cd',function(n,v){v-=e;n.textContent=v>=0?f(v):'overdue by '+f(v);"
       "n.style.color=v>=0?(v<10?'#ffd54f':''):'#ff8a80';});"
       "q('data-cu',function(n,v){n.textContent=f(v+e);});"
       "q('data-clk',function(n,v){n.textContent=c(v+e);});"
       "function rq(n){return parseFloat(n.getAttribute('data-req'))||1800;}"
       "q('data-rest',function(n,v){v+=e;var r=rq(n);n.textContent=(v<0?'-':'')+f(v)+' / '+f(r)+' ('+"
       "Math.max(0,Math.min(100,100*v/r)).toFixed(1)+'%)';});"
       "q('data-bar',function(n,v){n.style.width=Math.max(0,Math.min(100,100*(v+e)/rq(n)))+'%';});}"
       "u();setInterval(u,250);"
       "var cb=document.getElementById('mgbalAuto'),on=true;"
       "try{on=localStorage.getItem('mgbalAuto')!=='0';}catch(x){}"
       "cb.checked=on;cb.onchange=function(){try{localStorage.setItem('mgbalAuto',cb.checked?'1':'0');}catch(x){}"
       "if(cb.checked)location.reload();};";
  s += active ? "if(on)setTimeout(function(){if(cb.checked)location.reload();},10000);" : "";
  s += "})();</script></div>";

  return s;
}
