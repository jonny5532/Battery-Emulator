#include "MG-4-BATTERY.h"
#include <cmath>    //For unit test
#include <cstdarg>  //For va_list
#include <cstdio>   //For sprintf
#include <cstring>  //For unit test

//#include "esp_timer.h"
#include "../battery/BATTERIES.h"
#include "../communication/can/comm_can.h"
#include "../communication/contactorcontrol/comm_contactorcontrol.h"
#include "../datalayer/datalayer.h"
#include "../devboard/utils/common_functions.h"
#include "../devboard/utils/events.h"
#include "../devboard/utils/logging.h"

// Hard caps, applied on top of the BMS's own limits from 0x17E.
static const uint16_t MAX_CHARGE_POWER_W = 30000;
static const uint16_t MAX_DISCHARGE_POWER_W = 30000;
static const uint16_t DISCHARGE_MIN_SOC = 0;

// The BMS limits already derate for SoC and temperature, so the layers below
// are backstops that only bite at the extremes.

// Cell-voltage-based power derating (copied from MG-GEN1-BATTERY)

static constexpr int32_t CHARGE_TAPER_MV = 50;
static constexpr int32_t CHARGE_HYSTERESIS_MV = 10;

static constexpr int32_t DISCHARGE_TAPER_MV = 50;
static constexpr int32_t DISCHARGE_HYSTERESIS_MV = 25;

// Temperature-based power derating

// Temp thresholds for the two chemistries
static constexpr int32_t MIN_TEMP_NMC_DC = -100;
static constexpr int32_t MIN_TEMP_LFP_DC = 0;
static constexpr int32_t MAX_TEMP_DC = 500;
// Taper from the hard cap down to 0W over the last 5C before min temp (charge
// only) and max temp (both charge and discharge).
static constexpr int32_t TEMP_TAPER_DC = 50;
static constexpr int32_t MIN_WATTS_PER_DC = MAX_CHARGE_POWER_W / TEMP_TAPER_DC;
static constexpr int32_t MAX_CHG_WATTS_PER_DC = MAX_CHARGE_POWER_W / TEMP_TAPER_DC;
static constexpr int32_t MAX_DIS_WATTS_PER_DC = MAX_DISCHARGE_POWER_W / TEMP_TAPER_DC;

// 0x17E power limits: 11-bit fields in 0.5kW steps, 0x7FF while the BMS is
// still starting up.
static constexpr uint16_t BMS_LIMIT_INVALID = 0x7FF;
static constexpr uint32_t BMS_LIMIT_W_PER_COUNT = 500;

static uint8_t mg4_crc8(const uint8_t* d) {
  uint8_t crc = 0x00;
  for (uint8_t i = 0; i < 7; i++) {
    crc = crc8_table_SAE_J1850_ZER0[(crc ^ static_cast<uint8_t>(d[i])) % 256];
  }
  return crc;
}

// Final-XOR base key for the application-level seed/key algorithm.
static constexpr uint32_t MG4_SEC_APP_SECRET_KEY = 0xD18E0306u;

// MG4 BMS seed -> key algorithm (security level 1). The round count is derived
// from the seed MSB, then a 32-bit Fibonacci LFSR shifts left with feedback
// from bits 30, 24, 12 and 2, and the result is XORed with the secret base key.
uint8_t Mg4Battery::security_access_key(uint8_t level, const uint8_t* seed, uint16_t seed_len, uint8_t* key) const {
  if (level != 1 || seed_len != 4) {
    return 0;
  }
  uint32_t x = ((uint32_t)seed[0] << 24) | ((uint32_t)seed[1] << 16) | ((uint32_t)seed[2] << 8) | seed[3];

  // The firmware computes 0x29 + ((seed >> 24) & 6) and then runs its LOOP
  // one extra time, so the effective round count is 0x2A + ((seed >> 24) & 6).
  const uint8_t rounds = (uint8_t)(0x2A + ((x >> 24) & 0x06));

  for (uint8_t i = 0; i < rounds; i++) {
    const uint32_t feedback = ((x >> 30) ^ (x >> 24) ^ (x >> 12) ^ (x >> 2)) & 1u;
    x = (x << 1) | feedback;
  }

  x ^= MG4_SEC_APP_SECRET_KEY;
  key[0] = x >> 24;
  key[1] = x >> 16;
  key[2] = x >> 8;
  key[3] = x;
  return 4;
}

// Linear ramp 0..max, rounded to nearest. Used for simulating ramps in the FD
// frames. Saturates at max past `end` (no looping), which is what lets the
// free-running sequencer hold its final levels instead of replaying a loop.
static uint16_t mg4_ramp(int t, int start, int end, uint16_t max) {
  if (t <= start) {
    return 0;
  }
  if (t >= end) {
    return max;
  }
  return (uint16_t)(((t - start) * max + (end - start) / 2) / (end - start));
}

// Per-signal sequencers. Each threshold below is that signal's own timing in
// sequence ticks (10ms ticks for fast signals, 100ms ticks for slow ones),
// preserving the legacy 800-frame capture timing exactly. Unlike the old
// run-length tables they saturate at the final level past the end.
uint8_t Mg4Battery::seq_08a_request(uint32_t t) {
  if (t < SEQ_08A_REQ_T1) {
    return 0x00;
  }
  if (t < SEQ_08A_REQ_T2) {
    return 0x01;
  }
  return 0x21;
}

uint8_t Mg4Battery::seq_08a_flag(uint32_t t) {
  if (t < SEQ_08A_FLAG_T1) {
    return 0x00;
  }
  if (t < SEQ_08A_FLAG_T2) {
    return 0x08;
  }
  return 0x00;
}

uint8_t Mg4Battery::seq_08a_level(uint32_t t) {
  if (t < SEQ_08A_LVL_T1) {
    return 0x00;
  }
  if (t < SEQ_08A_LVL_T2) {
    return 0x20;
  }
  return 0x40;
}

uint8_t Mg4Battery::seq_313_stat(uint32_t t) {
  if (t < SEQ_313_STAT_T1) {
    return 0x01;
  }
  if (t < SEQ_313_STAT_T2) {
    return 0x03;
  }
  return 0x05;
}

uint8_t Mg4Battery::seq_314_val(uint32_t t) {
  if (t < SEQ_314_VAL_T1) {
    return 0x02;
  }
  if (t < SEQ_314_VAL_T2) {
    return 0x2E;
  }
  if (t < SEQ_314_VAL_T3) {
    return 0x4C;
  }
  if (t < SEQ_314_VAL_T4) {
    return 0x56;
  }
  return 0x57;
}

uint8_t Mg4Battery::seq_314_hi(uint32_t t) {
  if (t < SEQ_314_HI_T1) {
    return 0xC8;
  }
  if (t < SEQ_314_HI_T2) {
    return 0x08;
  }
  if (t < SEQ_314_HI_T3) {
    return 0xC8;
  }
  if (t < SEQ_314_HI_T4) {
    return 0x48;
  }
  if (t < SEQ_314_HI_T5) {
    return 0x88;
  }
  if (t < SEQ_314_HI_T6) {
    return 0xC8;
  }
  return 0x08;
}

// Free-running 15-value rolling counter. `tick` is the absolute transmit
// count (never reset), so the counter never jumps on state changes.
uint8_t Mg4Battery::seq_cnt15(uint32_t tick, uint8_t base, uint32_t phase) {
  return (uint8_t)(base + ((tick + phase) % 15));
}

// Linear taper from output_min to output_max over the input range.
static int32_t battery_linear_taper(int32_t input, int32_t input_min, int32_t input_max, int32_t output_min,
                                    int32_t output_max) {
  if (input <= input_min) {
    return output_min;
  } else if (input >= input_max) {
    return output_max;
  } else {
    // Linear interpolation
    return output_min + ((output_max - output_min) * (input - input_min)) / (input_max - input_min);
  }
}

/* Cell voltage based charge derating with hysteresis. Tapers linearly to 0 as
   cell_max_mV rises from (working_max_mV - taper_mV) to working_max_mV. Once
   tripped at working_max_mV the limit stays 0 until cell_max_mV drops back to
   working_max_mV - recover_mV. The tripped flag persists between calls. */
static int32_t battery_charge_power_by_cell_max(uint32_t cell_max_mV, uint32_t working_max_mV, uint32_t taper_mV,
                                                uint32_t recover_mV, int32_t max_charge_power_W, bool* tripped) {
  if (*tripped && cell_max_mV <= working_max_mV - recover_mV) {
    *tripped = false;
  } else if (!*tripped && cell_max_mV >= working_max_mV) {
    *tripped = true;
  }
  int32_t power = battery_linear_taper((int32_t)cell_max_mV, (int32_t)(working_max_mV - taper_mV),
                                       (int32_t)working_max_mV, max_charge_power_W, 0);
  return *tripped ? 0 : power;
}

/* Cell voltage based discharge derating with hysteresis. Tapers linearly to 0
   as cell_min_mV falls from (working_min_mV + taper_mV) to working_min_mV.
   Once tripped at working_min_mV the limit stays 0 until cell_min_mV recovers
   to working_min_mV + recover_mV. The tripped flag persists between calls. */
static int32_t battery_discharge_power_by_cell_min(uint32_t cell_min_mV, uint32_t working_min_mV, uint32_t taper_mV,
                                                   uint32_t recover_mV, int32_t max_discharge_power_W, bool* tripped) {
  if (*tripped && cell_min_mV >= working_min_mV + recover_mV) {
    *tripped = false;
  } else if (!*tripped && cell_min_mV <= working_min_mV) {
    *tripped = true;
  }
  int32_t power = battery_linear_taper((int32_t)cell_min_mV, (int32_t)working_min_mV,
                                       (int32_t)(working_min_mV + taper_mV), 0, max_discharge_power_W);
  return *tripped ? 0 : power;
}

/* Temperature based derating, low side: power scales linearly from 0 at
   min_temp_dC upwards at watts_per_dC per degree C. Below min_temp_dC the value
   goes negative (meaning "no power allowed" once intersected). */
static int32_t battery_power_by_low_temp(int32_t temp_min_dC, int32_t min_temp_dC, int32_t watts_per_dC) {
  return (temp_min_dC - min_temp_dC) * watts_per_dC;
}

/* Temperature based derating, high side: power scales linearly from 0 at
   max_temp_dC downwards at watts_per_dC per degree C. Above max_temp_dC the
   value goes negative (meaning "no power allowed" once intersected). */
static int32_t battery_power_by_high_temp(int32_t temp_max_dC, int32_t max_temp_dC, int32_t watts_per_dC) {
  return (max_temp_dC - temp_max_dC) * watts_per_dC;
}

void Mg4Battery::snap_tick() {
  if (datalayer.battery.info.chemistry != battery_chemistry_enum::LFP) {
    return;
  }
  if (cell_voltage_freshness <= 0) {
    return;
  }
  uint16_t cell_max_mV = datalayer.battery.status.cell_max_voltage_mV;
  snap_tick_attempt(cell_max_mV);
  // Hold the forced 100% from SNAP_ABSORB_MV down to SNAP_HOLD_MV, so the
  // reported SoC doesn't flip as the cells cycle around the post-snap taper.
  if (!snapEnded || cell_max_mV < SNAP_HOLD_MV) {
    snapHoldFull = false;
  } else if (cell_max_mV >= SNAP_ABSORB_MV) {
    snapHoldFull = true;
  }
}

void Mg4Battery::snap_tick_attempt(uint16_t cell_max_mV) {
  if (cell_max_mV < SNAP_RESET_MV) {
    snapEnded = false;
    snap_over_s = 0;
    snap_absorb_s = 0;
    snap_ema_dA = 0.0f;
    snapAbsorbing = false;
    return;
  }
  if (snapEnded) {
    return;
  }
  if (cell_max_mV >= SNAP_ABORT_MV) {
    snapEnded = true;
    return;
  }
  // Only snap within a safe temperature window, judged from absorption on so
  // a pack that warms up during the charge still gets its attempt.
  if (snapAbsorbing || cell_max_mV >= SNAP_ABSORB_MV) {
    if (datalayer.battery.status.temperature_min_dC <= SNAP_MIN_TEMP_DC ||
        datalayer.battery.status.temperature_max_dC >= SNAP_MAX_TEMP_DC) {
      snapEnded = true;
      return;
    }
  }
  // Skip snapping if SoC is already high enough - no drift worth correcting.
  if (cell_max_mV >= SNAP_SKIP_MV && datalayer.battery.status.real_soc >= SNAP_SKIP_SOC) {
    snapEnded = true;
    return;
  }
  if (cell_max_mV >= SNAP_ABSORB_MV) {
    snapAbsorbing = true;
  }
  if (snapAbsorbing) {
    snap_absorb_s++;
  }
  // Latches on the first second over SNAP_OVER_MV, so a cell hovering around
  // the threshold can't keep restarting the timer.
  if (snap_over_s > 0 || cell_max_mV >= SNAP_OVER_MV) {
    snap_over_s++;
  }
  // ~30s exponential moving average of charge current (+ = charging, clamp discharge to 0).
  float chg_dA = (float)datalayer.battery.status.current_dA;
  if (chg_dA < 0.0f) {
    chg_dA = 0.0f;
  }
  snap_ema_dA += SNAP_EMA_ALPHA * (chg_dA - snap_ema_dA);
  bool current_done = (cell_max_mV >= SNAP_ABSORB_MV) && (snap_ema_dA < (float)SNAP_MIN_DA);
  if (snap_over_s >= SNAP_OVER_S || snap_absorb_s >= SNAP_ABSORB_MAX_S || current_done) {
    snapEnded = true;
  }
}

bool Mg4Battery::snap_should_force_soc() {
  return datalayer.battery.info.chemistry == battery_chemistry_enum::LFP && snapHoldFull && cell_voltage_freshness > 0;
}

int32_t Mg4Battery::snap_clamp_power_W() {
  uint16_t v_dV = datalayer.battery.status.voltage_dV;
  if (v_dV == 0) {
    v_dV = (uint16_t)(datalayer.battery.info.number_of_cells * 33u);  // ~3.3V/cell fallback
  }
  int32_t w = ((int32_t)SNAP_MAX_DA * (int32_t)v_dV) / 100;
  return w > 0 ? w : 0;
}

#ifdef MG4_AC_SNAP
// ---- SoC snap via a drive -> AC switch (see MG-4-BATTERY.h) ----

const char* Mg4Battery::acsnap_label() const {
  switch (acsnap) {
    case AcSnap::ARMED:
      return "armed";
    case AcSnap::WAIT:
      return "1A, waiting for the cells and isolation";
    case AcSnap::SWITCHING:
      return "in AC charge mode, waiting for charge complete";
    case AcSnap::RETURNING:
      return "back in drive, waiting for 100%";
    case AcSnap::COOLDOWN:
      return "1A, waiting to retry";
    case AcSnap::DONE:
      return "done";
  }
  return "?";
}

void Mg4Battery::acsnap_set(AcSnap next) {
  acsnap = next;
  acsnap_state_s = 0;
}

void Mg4Battery::acsnap_finish(const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  vsnprintf(acsnap_result, sizeof(acsnap_result), fmt, args);
  va_end(args);
  logging.printf("[MG4] AC snap %s\n", acsnap_result);
  acsnap_set(AcSnap::DONE);
}

bool Mg4Battery::acsnap_iso_ready() const {
  if (iso_freshness <= 0 || !iso_bcast_valid || iso_bcast_raw < SNAP_AC_ISO_BAD_BELOW) {
    return false;
  }
  return !SNAP_AC_ISO_CONFIRM || iso_good_in_cycle >= 2;
}

int32_t Mg4Battery::acsnap_limit_W(int32_t upstream_W) const {
  const int32_t one_amp_W = (SNAP_AC_DA * (int32_t)datalayer.battery.status.voltage_dV) / 100;
  if (acsnap == AcSnap::DONE) {
    return -1;  // the cell-max taper stops charge at SNAP_AC_TRIGGER_MV
  }
  if (acsnap == AcSnap::ARMED) {
    // Approach: the limit so far at SNAP_AC_TAPER_MV, down to 1A at the trigger.
    const int32_t vmax = datalayer.battery.status.cell_max_voltage_mV;
    if (vmax < SNAP_AC_TAPER_MV || upstream_W <= one_amp_W) {
      return -1;
    }
    return battery_linear_taper(vmax, SNAP_AC_TAPER_MV, SNAP_AC_TRIGGER_MV, upstream_W, one_amp_W);
  }
  if (acsnap_cut) {
    return 0;
  }
  return one_amp_W;
}

// Once a second. A wake with a high cell blocks the attempt until the cells have been low for a
// while (see SNAP_AC_WAKE_MV). A BMS that was already closed when we first heard it (we
// rebooted under it) isn't a wake we saw, so it doesn't block.
void Mg4Battery::acsnap_wake_tick(unsigned long now_ms) {
  if (acsnap_wake_watch && now_ms - acsnap_wake_start_ms >= (unsigned long)SNAP_AC_WAKE_WINDOW_MS) {
    acsnap_wake_watch = false;
    if (acsnap_wake_high && acsnap_wake_state != 7) {
      if (!acsnap_wake_blocked) {
        logging.printf("[MG4] AC snap blocked: the BMS woke with a cell at or above %d mV\n", SNAP_AC_WAKE_MV);
      }
      acsnap_wake_blocked = true;
      acsnap_wake_low_s = 0;
    }
  }
  if (!acsnap_wake_blocked || acsnap_wake_watch) {
    return;
  }
  if (cell_voltage_freshness > 0 && datalayer.battery.status.cell_max_voltage_mV < SNAP_AC_WAKE_MV) {
    if (++acsnap_wake_low_s >= SNAP_AC_WAKE_CLEAR_S) {
      acsnap_wake_blocked = false;
      logging.printf("[MG4] AC snap unblocked: cells below %d mV for %ds\n", SNAP_AC_WAKE_MV, SNAP_AC_WAKE_CLEAR_S);
    }
  } else {
    acsnap_wake_low_s = 0;
  }
}

void Mg4Battery::acsnap_tick() {
  acsnap_wake_tick(last_tick_ms);
  if (datalayer.battery.info.chemistry != battery_chemistry_enum::LFP || cell_voltage_freshness <= 0 ||
      soc_freshness <= 0) {
    if (acsnap == AcSnap::SWITCHING) {
      logging.printf("[MG4] AC snap: BMS data stale, back to drive\n");
      acsnap_set(AcSnap::COOLDOWN);
    }
    return;
  }
  const int32_t vmax = datalayer.battery.status.cell_max_voltage_mV;
  const uint16_t soc = bms_soc_centipercent;
  const bool closed = contactorState == ContactorState::CLOSED && pack_contactors.isClosed();
  if (vmax >= SNAP_AC_HOLD_MAX_MV) {
    acsnap_cut = true;
  } else if (vmax < SNAP_AC_RESUME_MV) {
    acsnap_cut = false;
  }
  acsnap_state_s++;

  // A failed attempt: retry from drive after a while, or give up.
  auto failed = [&](const char* why) {
    if (acsnap_tries >= SNAP_AC_MAX_TRIES) {
      acsnap_finish("gave up after %u attempts: %s", acsnap_tries, why);
    } else {
      logging.printf("[MG4] AC snap attempt %u failed: %s; retrying in %ds\n", acsnap_tries, why, SNAP_AC_RETRY_S);
      acsnap_set(AcSnap::COOLDOWN);
    }
  };

  switch (acsnap) {
    case AcSnap::ARMED:
      if (vmax >= SNAP_AC_TRIGGER_MV) {
        acsnap_tries = 0;
        acsnap_result[0] = 0;
        if (soc >= SNAP_AC_FULL_SOC_CP) {
          acsnap_finish("skipped: BMS already at %u.%02u%%", soc / 100, soc % 100);
          break;
        }
        if (acsnap_wake_blocked) {
          // Our block only lifts below SNAP_AC_WAKE_MV, under the SNAP_RESET_MV re-arm, so an
          // attempt can't succeed before this charge ends. DONE still stops charge at the trigger.
          acsnap_finish("not possible this charge: the BMS woke with a cell at or above %d mV", SNAP_AC_WAKE_MV);
          break;
        }
        logging.printf("[MG4] AC snap: cell max %ld mV, holding 1A (BMS SoC %u.%02u%%)\n", (long)vmax, soc / 100,
                       soc % 100);
        acsnap_set(AcSnap::WAIT);
      }
      break;
    case AcSnap::WAIT:
    case AcSnap::COOLDOWN:
      if (vmax < SNAP_RESET_MV) {
        logging.printf("[MG4] AC snap: cells fell below %d mV, re-armed\n", SNAP_RESET_MV);
        acsnap_set(AcSnap::ARMED);
        break;
      }
      if (acsnap_wake_blocked) {
        // The BMS woke (or restarted) with a high cell while we were waiting.
        acsnap_finish("stopped: the BMS woke with a cell at or above %d mV", SNAP_AC_WAKE_MV);
        break;
      }
      if (acsnap == AcSnap::COOLDOWN) {
        if (acsnap_state_s >= SNAP_AC_RETRY_S) {
          acsnap_set(AcSnap::WAIT);
        }
        break;
      }
      if (acsnap_state_s >= SNAP_AC_WAIT_MAX_S) {
        acsnap_finish("gave up: no switch within %d min", SNAP_AC_WAIT_MAX_S / 60);
        break;
      }
      if (soc >= SNAP_AC_FULL_SOC_CP) {
        acsnap_finish("skipped: BMS reached %u.%02u%% at 1A", soc / 100, soc % 100);
        break;
      }
      if (closed && bms_driving() && acsnap_state_s > SNAP_AC_SETTLE_S && vmax >= SNAP_AC_TRIGGER_MV &&
          acsnap_iso_ready() && datalayer.battery.status.current_dA <= SNAP_AC_MAX_MEASURED_DA) {
        acsnap_tries++;
        acsnap_iso_bad = false;
        acsnap_iso_window_logged = false;
        acsnap_abort_reason = nullptr;
        acsnap_soc_at_switch = soc;
        acsnap_switch_tick = mg4_seq_tick;
        acsnap_saw_ac_pn = false;
        logging.printf(
            "[MG4] AC snap attempt %u: switching to AC charge (cell max %ld mV, isolation %s%lu kOhm, "
            "SoC %u.%02u%%)\n",
            acsnap_tries, (long)vmax, iso_bcast_raw == 0x3FFF ? ">= " : "",
            (unsigned long)iso_bcast_raw * ISO_OHMS_PER_COUNT / 1000, soc / 100, soc % 100);
        acsnap_set(AcSnap::SWITCHING);
      }
      break;
    case AcSnap::SWITCHING:
      if (bms_pn_received && bms_pn == 0x13 && !acsnap_saw_ac_pn) {
        acsnap_saw_ac_pn = true;
        logging.printf("[MG4] AC snap: BMS reports AC charge (PN 13) %lds after the switch\n", (long)acsnap_state_s);
      }
      if (!acsnap_iso_window_logged && acsnap_state_s >= SNAP_AC_ISO_WINDOW_S && !acsnap_iso_bad) {
        acsnap_iso_window_logged = true;
        logging.printf("[MG4] AC snap: %ds isolation window passed with no low reading\n", SNAP_AC_ISO_WINDOW_S);
      }
      if (!closed) {
        acsnap_finish("stopped: contactors no longer closed");
      } else if (acsnap_iso_bad || iso_freshness <= 0) {
        // The BMS leaves AC charge on its own low reading. Back to drive; RETURNING then tells a
        // snap that had already happened (charge complete before the low reading) from a failure.
        if (acsnap_iso_bad) {
          logging.printf("[MG4] AC snap: low isolation reading %lu kOhm %lds after the switch, back to drive\n",
                         (unsigned long)acsnap_iso_bad_raw * ISO_OHMS_PER_COUNT / 1000, (long)acsnap_state_s);
          acsnap_abort_reason = "low isolation reading in AC mode";
        } else {
          logging.printf("[MG4] AC snap: no isolation broadcast, back to drive\n");
          acsnap_abort_reason = "isolation broadcast lost in AC mode";
        }
        acsnap_set(AcSnap::RETURNING);
      } else if (soc >= acsnap_soc_at_switch + SNAP_AC_SOC_RISE_CP) {
        logging.printf("[MG4] AC snap: charge complete after %lds (SoC %u.%02u -> %u.%02u%%), back to drive\n",
                       (long)acsnap_state_s, acsnap_soc_at_switch / 100, acsnap_soc_at_switch % 100, soc / 100,
                       soc % 100);
        acsnap_set(AcSnap::RETURNING);
      } else if (acsnap_state_s >= SNAP_AC_TIMEOUT_S) {
        if (acsnap_saw_ac_pn) {
          failed("no charge complete in AC mode");
        } else {
          static char why[64];
          snprintf(why, sizeof(why), "BMS never reported AC charge (PN %02X)", bms_pn);
          failed(why);
        }
      }
      break;
    case AcSnap::RETURNING:
      // Success needs both the SoC and the BMS back in drive (PN 0x01 takes ~10s).
      if (soc >= SNAP_AC_DONE_SOC_CP && bms_driving()) {
        acsnap_finish("succeeded on attempt %u: BMS SoC %u.%02u%% (was %u.%02u%%), back in drive after %lds",
                      acsnap_tries, soc / 100, soc % 100, acsnap_soc_at_switch / 100, acsnap_soc_at_switch % 100,
                      (long)acsnap_state_s);
      } else if (bms_driving() && soc < SNAP_AC_DONE_SOC_CP) {
        // Back in drive the SoC is final (leaving AC charge completes any ramp at once).
        failed(acsnap_abort_reason ? acsnap_abort_reason : "SoC didn't reach 100% back in drive");
      } else if (acsnap_state_s >= SNAP_AC_RETURN_S) {
        if (soc >= SNAP_AC_DONE_SOC_CP) {
          // The snap happened; the mode problem is reported by the mismatch check below.
          acsnap_finish("SoC reset to %u.%02u%%, but the BMS is not back in drive (%s, PN %02X)", soc / 100, soc % 100,
                        bms_mode_label(), bms_pn);
        } else {
          failed(acsnap_abort_reason ? acsnap_abort_reason : "SoC didn't reach 100% back in drive");
        }
      }
      break;
    case AcSnap::DONE:
      if (vmax < SNAP_RESET_MV) {
        logging.printf("[MG4] AC snap: cells fell below %d mV, re-armed\n", SNAP_RESET_MV);
        acsnap_set(AcSnap::ARMED);
      }
      break;
  }

  // We send drive frames in every state but SWITCHING: the BMS should report PN 0x01 while closed.
  if (closed && !acsnap_ac_frames() && bms_charging()) {
    if (++acsnap_mode_mismatch_s == SNAP_AC_MODE_WARN_S) {
      logging.printf("[MG4] AC snap: BMS still reports %s (PN %02X) %ds after the drive frames resumed\n",
                     bms_mode_label(), bms_pn, SNAP_AC_MODE_WARN_S);
    }
  } else {
    if (acsnap_mode_mismatch_s >= SNAP_AC_MODE_WARN_S) {
      logging.printf("[MG4] AC snap: BMS back in %s after %lds\n", bms_mode_label(), (long)acsnap_mode_mismatch_s);
    }
    acsnap_mode_mismatch_s = 0;
  }
}

void Mg4Battery::render_acsnap_html(String& html) {
  char buf[ACSNAP_HTML_BUDGET];
  snprintf(buf, sizeof(buf), "AC-switch SoC snap: %s%s (attempts %u)%s%s", acsnap_label(),
           acsnap_wake_blocked ? ", blocked by a high-cell wake" : "", acsnap_tries,
           acsnap_result[0] ? "<br>Last: " : "", acsnap_result);
  html += buf;
}
#else
// ---- SoC correction from the cell voltages (see MG-4-BATTERY.h) ----

const char* Mg4Battery::socfix_label(SocFix kind) {
  switch (kind) {
    case SocFix::NONE:
      return "none";
    case SocFix::TOP_LOW:
      return "cells full, BMS low";
    case SocFix::TOP_HIGH:
      return "BMS full, cells not";
    case SocFix::BOTTOM_HIGH:
      return "cells nearly empty, BMS high";
    case SocFix::BOTTOM_LOW:
      return "BMS nearly empty, cells not";
  }
  return "?";
}

void Mg4Battery::socfix_write(SocFix kind) {
  const uint16_t max_mV = datalayer.battery.status.cell_max_voltage_mV;
  const uint16_t min_mV = datalayer.battery.status.cell_min_voltage_mV;
  // 0xB046 takes the BMS's internal SoC, which reads within 0.2% of the 0x15B one we use up here.
  const bool started = kind == SocFix::TOP_HIGH ? start_soc_write(SET_SOC_DID, SOCFIX_STEP_CP / 10)
                                                : start_relearn(last_tick_ms, max_mV, min_mV);
  if (!started) {
    return;  // another UDS request is queued: try again next second
  }
  socfix_kind = kind;
  socfix_before_cp = bms_soc_centipercent;
  socfix_state = SocFixState::WRITING;
  socfix_state_s = 0;
  if (kind == SocFix::BOTTOM_HIGH) {
    socfix_empty_tried = true;
  } else if (kind == SocFix::BOTTOM_LOW) {
    socfix_not_empty_tried = true;
  }
  socfix_high_charge_s = 0;
  socfix_high_rest_s = 0;
  socfix_empty_s = 0;
  socfix_not_empty_s = 0;
  logging.printf("[MG4] SoC correction (%s): BMS %u.%02u%%, cells %u-%u mV\n", socfix_label(kind),
                 socfix_before_cp / 100, socfix_before_cp % 100, min_mV, max_mV);
}

void Mg4Battery::socfix_failed(const char* why) {
  socfix_state = SocFixState::WATCHING;
  if (socfix_fails < 255) {
    socfix_fails++;
  }
  const bool give_up = socfix_fails >= SOCFIX_MAX_FAILS;
  socfix_cooldown_s = give_up ? SOCFIX_FAIL_COOLDOWN_S : SOCFIX_COOLDOWN_S;
  if (give_up && socfix_kind == SocFix::TOP_LOW) {
    socfix_top_done = true;
  }
  snprintf(socfix_result, sizeof(socfix_result), "%s: failed, %s", socfix_label(socfix_kind), why);
  logging.printf("[MG4] SoC correction %s\n", socfix_result);
}

// Follows a write through to the BMS reporting the new SoC.
void Mg4Battery::socfix_write_tick() {
  socfix_state_s++;
  if (socfix_state == SocFixState::WRITING) {
    if (soc_write_state == Relearn::DONE) {
      socfix_state = SocFixState::VERIFYING;
      socfix_state_s = 0;
    } else if (soc_write_state == Relearn::FAILED) {
      socfix_failed(soc_write_error);
    } else if (socfix_state_s >= SOCFIX_WRITE_MAX_S) {
      soc_write_state = Relearn::FAILED;
      socfix_failed("the write never finished");
    }
    return;
  }

  const uint16_t soc = bms_soc_centipercent;
  bool ok = false;
  switch (socfix_kind) {
    case SocFix::TOP_LOW:
      ok = soc >= SOCFIX_GOOD_CP;
      break;
    case SocFix::TOP_HIGH:
      ok = soc < SOCFIX_GOOD_CP;
      break;
    case SocFix::BOTTOM_HIGH:
      ok = soc + SOCFIX_MIN_CHANGE_CP <= socfix_before_cp;
      break;
    case SocFix::BOTTOM_LOW:
      ok = soc >= socfix_before_cp + SOCFIX_MIN_CHANGE_CP;
      break;
    case SocFix::NONE:
      break;
  }
  if (!ok) {
    if (socfix_state_s >= SOCFIX_VERIFY_S) {
      char why[64];
      snprintf(why, sizeof(why), "accepted, but the BMS still reads %u.%02u%%", soc / 100, soc % 100);
      socfix_failed(why);
    }
    return;
  }
  socfix_state = SocFixState::WATCHING;
  socfix_fails = 0;
  socfix_cooldown_s = SOCFIX_COOLDOWN_S;
  socfix_count++;
  if (socfix_kind == SocFix::TOP_LOW) {
    socfix_top_done = true;
    socfix_full_trusted = true;
  } else if (socfix_kind == SocFix::TOP_HIGH) {
    socfix_full_trusted = false;
    socfix_report_hold = true;
  }
  snprintf(socfix_result, sizeof(socfix_result), "%s: %u.%02u%% -> %u.%02u%%", socfix_label(socfix_kind),
           socfix_before_cp / 100, socfix_before_cp % 100, soc / 100, soc % 100);
  logging.printf("[MG4] SoC correction done, %s\n", socfix_result);
}

// The top of a charge: decide when the cells are full, and correct the BMS if it reads low.
void Mg4Battery::socfix_top_tick(bool ready) {
  const int32_t vmax = datalayer.battery.status.cell_max_voltage_mV;
  const int32_t dA = datalayer.battery.status.current_dA;
  const uint16_t soc = bms_soc_centipercent;

  if (vmax < SOCFIX_REARM_MV) {
    socfix_top_reached = false;
    socfix_top_full = false;
    socfix_top_done = false;
    socfix_top_s = 0;
    socfix_top_hold_s = 0;
    socfix_top_settle_s = 0;
    return;
  }
  if (vmax >= SOCFIX_TOP_MV) {
    socfix_top_reached = true;
  }
  if (!socfix_top_reached || socfix_top_done) {
    return;
  }

  if (!socfix_top_full) {
    const bool quiet = dA <= SOCFIX_QUIET_DA && dA >= -SOCFIX_QUIET_DA;
    socfix_top_s++;
    socfix_top_hold_s = quiet && vmax >= SOCFIX_TOP_MV - SOCFIX_TOP_HYST_MV ? socfix_top_hold_s + 1 : 0;
    socfix_top_settle_s = quiet ? socfix_top_settle_s + 1 : 0;
    if (socfix_top_hold_s < SOCFIX_TOP_HOLD_S && socfix_top_settle_s < SOCFIX_TOP_SETTLE_S) {
      if (socfix_top_s >= SOCFIX_TOP_MAX_S) {
        socfix_top_done = true;
        snprintf(socfix_result, sizeof(socfix_result), "gave up at the top: the current never settled");
        logging.printf("[MG4] SoC correction %s\n", socfix_result);
      }
      return;
    }
    socfix_top_full = true;
    socfix_report_hold = false;
    logging.printf("[MG4] Cells full (max %ld mV), BMS SoC %u.%02u%%\n", (long)vmax, soc / 100, soc % 100);
  }

  if (soc >= SOCFIX_GOOD_CP) {
    socfix_full_trusted = true;
    socfix_top_done = true;
    return;
  }
  if (datalayer.battery.status.temperature_min_dC <= SOCFIX_MIN_TEMP_DC ||
      datalayer.battery.status.temperature_max_dC >= SOCFIX_MAX_TEMP_DC) {
    socfix_top_done = true;
    snprintf(socfix_result, sizeof(socfix_result), "%s: skipped, outside 5-45 C", socfix_label(SocFix::TOP_LOW));
    logging.printf("[MG4] SoC correction %s\n", socfix_result);
    return;
  }
  if (ready && vmax < RELEARN_MAX_CELL_MV) {
    socfix_write(SocFix::TOP_LOW);
  }
}

// Once a second.
void Mg4Battery::socfix_tick() {
  if (datalayer.battery.info.chemistry != battery_chemistry_enum::LFP) {
    return;
  }
  if (socfix_cooldown_s > 0) {
    socfix_cooldown_s--;
  }
  if (socfix_state != SocFixState::WATCHING) {
    socfix_write_tick();
    return;
  }
  if (cell_voltage_freshness <= 0 || soc_freshness <= 0 || temp_freshness <= 0 ||
      contactorState != ContactorState::CLOSED || !pack_contactors.isClosed() || bal_cycle == BalCycle::QUICK) {
    socfix_high_charge_s = 0;
    socfix_high_rest_s = 0;
    socfix_empty_s = 0;
    socfix_not_empty_s = 0;
    socfix_top_hold_s = 0;
    socfix_top_settle_s = 0;
    return;
  }

  const int32_t vmax = datalayer.battery.status.cell_max_voltage_mV;
  const int32_t vmin = datalayer.battery.status.cell_min_voltage_mV;
  const int32_t dA = datalayer.battery.status.current_dA;
  const int32_t abs_dA = dA < 0 ? -dA : dA;
  const uint16_t soc = bms_soc_centipercent;
  const bool ready = socfix_cooldown_s <= 0;

  if (soc < SOCFIX_GOOD_CP) {
    socfix_full_trusted = false;
  }
  if (soc < SOCFIX_HOLD_MIN_CP) {
    socfix_report_hold = false;
  }
  if (vmin >= SOCFIX_LEFT_EMPTY_MV || soc < SOCFIX_EMPTY_CP) {
    socfix_empty_tried = false;
  }
  if (vmin < SOCFIX_EMPTY_MV || soc > SOCFIX_EMPTY_CP) {
    socfix_not_empty_tried = false;
  }

  socfix_top_tick(ready);
  if (socfix_state != SocFixState::WATCHING) {
    return;
  }

  if (datalayer.battery.status.temperature_min_dC <= SOCFIX_MIN_TEMP_DC ||
      datalayer.battery.status.temperature_max_dC >= SOCFIX_MAX_TEMP_DC) {
    return;
  }

  auto held = [](int32_t& seconds, bool condition) {
    seconds = condition ? seconds + 1 : 0;
    return seconds;
  };
  const bool bms_full = soc >= SOCFIX_FULL_CP;
  const bool at_rest = abs_dA < SOCFIX_REST_DA;
  held(socfix_high_charge_s, bms_full && dA >= SOCFIX_CHARGING_DA && vmax < SOCFIX_NOT_FULL_MV);
  held(socfix_high_rest_s, bms_full && at_rest && vmax < SOCFIX_NOT_FULL_REST_MV);
  held(socfix_empty_s, vmin < SOCFIX_EMPTY_MV && vmin > RELEARN_MIN_CELL_MV && vmax < RELEARN_MAX_CELL_MV &&
                           abs_dA <= SOCFIX_EMPTY_DA && soc >= SOCFIX_EMPTY_CP && !socfix_empty_tried);
  held(socfix_not_empty_s,
       soc <= SOCFIX_NOT_EMPTY_CP && at_rest && vmin > SOCFIX_NOT_EMPTY_MV && !socfix_not_empty_tried);
  if (!ready) {
    return;
  }
  if (socfix_high_charge_s >= SOCFIX_LOAD_S || socfix_high_rest_s >= SOCFIX_REST_S) {
    socfix_write(SocFix::TOP_HIGH);
  } else if (socfix_empty_s >= SOCFIX_LOAD_S) {
    socfix_write(SocFix::BOTTOM_HIGH);
  } else if (socfix_not_empty_s >= SOCFIX_REST_S) {
    socfix_write(SocFix::BOTTOM_LOW);
  }
}

int32_t Mg4Battery::socfix_limit_W(int32_t upstream_W) {
  const int32_t vmax = datalayer.battery.status.cell_max_voltage_mV;
  if (vmax >= SOCFIX_CUT_MV) {
    socfix_cut = true;
  } else if (vmax < SOCFIX_RESUME_MV) {
    socfix_cut = false;
  }
  if (socfix_cut) {
    return 0;
  }
  if (socfix_top_done) {
    return -1;  // the cell-max taper stops charge at SOCFIX_TOP_MV
  }
  const int32_t hold_W = (SOCFIX_HOLD_DA * (int32_t)datalayer.battery.status.voltage_dV) / 100;
  if (socfix_top_reached) {
    return hold_W;
  }
  if (vmax < SOCFIX_TAPER_MV || upstream_W <= hold_W) {
    return -1;
  }
  return battery_linear_taper(vmax, SOCFIX_TAPER_MV, SOCFIX_TOP_MV, upstream_W, hold_W);
}

void Mg4Battery::render_socfix_html(String& html) {
  char buf[SOCFIX_HTML_BUDGET];
  const char* state = "watching";
  if (socfix_state != SocFixState::WATCHING) {
    state = "writing";
  } else if (socfix_top_done || socfix_top_full) {
    state = "top of charge, finished";
  } else if (socfix_top_reached) {
    state = "top of charge, holding 1A";
  } else if (socfix_report_hold) {
    state = "BMS stepped down, reporting 99% until the cells are full";
  }
  snprintf(buf, sizeof(buf), "SoC correction: %s (BMS reads %u.%02u%%, %lu made)%s%s", state,
           bms_soc_centipercent / 100, bms_soc_centipercent % 100, (unsigned long)socfix_count,
           socfix_result[0] ? "<br>Last: " : "", socfix_result);
  html += buf;
}
#endif  // MG4_AC_SNAP

uint16_t Mg4Battery::reported_soc() {
#ifndef MG4_AC_SNAP
  if (datalayer.battery.info.chemistry == battery_chemistry_enum::LFP && cell_voltage_freshness > 0) {
    if (socfix_top_full) {
      return 10000;
    }
    if (socfix_report_hold) {
      return SOCFIX_FULL_CP;
    }
    if (bms_soc_centipercent > SOCFIX_FULL_CP && !socfix_full_trusted &&
        datalayer.battery.status.cell_max_voltage_mV < SOCFIX_FULLISH_MV) {
      return SOCFIX_FULL_CP;  // the cells don't back up a full BMS (yet)
    }
  }
#endif
  return snap_should_force_soc() ? 10000 : bms_soc_centipercent;
}

uint32_t Mg4Battery::calculate_max_discharge_power_W() {
  // Fail-closed: no fresh cell voltages, temperatures or BMS limits means we
  // cannot prove the pack is safe, so allow no power. This also covers the
  // boot window before the first 0x12C/0x17E frames (and the BMS's own
  // startup, while it reports its limits as invalid).
  if (cell_voltage_freshness <= 0 || temp_freshness <= 0 || bms_limit_freshness <= 0) {
    return 0;
  }

  // The BMS's own limit, capped at our hard max.
  int32_t max_discharge_power_W = MAX_DISCHARGE_POWER_W;
  if ((int32_t)bms_max_discharge_W < max_discharge_power_W) {
    max_discharge_power_W = bms_max_discharge_W;
  }

  // Cellvoltage-based power derating. Taper linearly to zero over the last
  // DISCHARGE_TAPER_MV above working_cell_min_mV, then latch at zero (with
  // hysteresis) until the cell voltage recovers past the trip threshold.
  {
    // Freshness already gated above.
    const int32_t cell_power_W = battery_discharge_power_by_cell_min(
        datalayer.battery.status.cell_min_voltage_mV, working_cell_min_mV, DISCHARGE_TAPER_MV, DISCHARGE_HYSTERESIS_MV,
        MAX_DISCHARGE_POWER_W, &voltageAtCellMin);
    if (cell_power_W < max_discharge_power_W) {
      max_discharge_power_W = cell_power_W;
    }
  }

  // Temperature-based power derating: high temperature limits both charge and
  // discharge. Freshness already gated above, so a default/uninitialized
  // value of 0 dC can no longer slip through as an at-limit reading.
  {
    const int32_t temp_high_power_W =
        battery_power_by_high_temp(datalayer.battery.status.temperature_max_dC, MAX_TEMP_DC, MAX_DIS_WATTS_PER_DC);
    if (temp_high_power_W < max_discharge_power_W) {
      max_discharge_power_W = temp_high_power_W;
    }
  }

  // No SoC-based derating: the BMS limit already falls to zero at empty.

  if (!batteryIdentified) {
    max_discharge_power_W = 0;
  }

  return max_discharge_power_W > 0 ? max_discharge_power_W : 0;
}

uint32_t Mg4Battery::calculate_max_charge_power_W() {
  // Fail-closed: see calculate_max_discharge_power_W().
  if (cell_voltage_freshness <= 0 || temp_freshness <= 0 || bms_limit_freshness <= 0) {
    return 0;
  }

  const bool lfp = datalayer.battery.info.chemistry == battery_chemistry_enum::LFP;
  const bool snap_clamping = lfp && !snapEnded && snapAbsorbing;
  const bool snap_overrides_bms = snap_clamping && datalayer.battery.status.cell_max_voltage_mV >= SNAP_BMS_OVERRIDE_MV;

  // The BMS's own limit, capped at our hard max. Skipped while the snap clamp
  // is active near the top: the BMS cuts charge to 0 at ~3.70V, short of
  // SNAP_OVER_MV, and the snap's own end conditions bound how long the 2A
  // override can run. A cut below SNAP_BMS_OVERRIDE_MV is always respected.
  int32_t max_charge_power_W = MAX_CHARGE_POWER_W;
  if (!snap_overrides_bms && (int32_t)bms_max_charge_W < max_charge_power_W) {
    max_charge_power_W = bms_max_charge_W;
  }

  // Cellvoltage-based power derating. Taper linearly to zero over the last
  // CHARGE_TAPER_MV below working_cell_max_mV, then latch at zero (with
  // hysteresis) until the cell voltage recovers past the trip threshold.
  // LFP snap special-cases:
  // - While a snap is in (latched) absorption, the taper (and, from
  //   SNAP_BMS_OVERRIDE_MV, the BMS limit above) is replaced by a 2A clamp. SNAP_ABORT_MV in snap_tick() and the
  //   safety.cpp cell overvoltage limit bound the voltage instead.
  // - Once the snap has ended (succeeded, skipped or given up), taper to
  //   SNAP_ABSORB_MV instead, so the pack keeps working normally below the
  //   knee until it re-arms at SNAP_RESET_MV.
  {
    // Freshness already gated above.
    int32_t cell_power_W;
    if (snap_clamping) {
      cell_power_W = snap_clamp_power_W();
    } else {
      int32_t cell_max_limit_mV = (lfp && snapEnded) ? SNAP_ABSORB_MV : working_cell_max_mV;
#ifdef MG4_AC_SNAP
      if (lfp && acsnap == AcSnap::DONE) {
        cell_max_limit_mV = SNAP_AC_TRIGGER_MV;
      }
#else
      if (lfp && !SNAP_IN_DRIVE && socfix_top_done) {
        cell_max_limit_mV = SOCFIX_TOP_MV;
      }
#endif
      cell_power_W = battery_charge_power_by_cell_max(datalayer.battery.status.cell_max_voltage_mV, cell_max_limit_mV,
                                                      CHARGE_TAPER_MV, CHARGE_HYSTERESIS_MV, MAX_CHARGE_POWER_W,
                                                      &voltageAtCellMax);
    }
    if (cell_power_W < max_charge_power_W) {
      max_charge_power_W = cell_power_W;
    }
  }

  // The top-of-charge taper and 1A hold (0 above the hold band).
  if (!SNAP_IN_DRIVE && lfp) {
#ifdef MG4_AC_SNAP
    const int32_t snap_W = acsnap_limit_W(max_charge_power_W);
#else
    const int32_t snap_W = socfix_limit_W(max_charge_power_W);
#endif
    if (snap_W >= 0 && snap_W < max_charge_power_W) {
      max_charge_power_W = snap_W;
    }
  }

  // Temperature-based power derating: high temperature limits both charge and
  // discharge, low temperature limits charge only. Freshness already gated
  // above, so a default/uninitialized value of 0 dC can no longer slip
  // through as an at-limit reading.
  {
    const int32_t MIN_TEMP_DC =
        datalayer.battery.info.chemistry == battery_chemistry_enum::LFP ? MIN_TEMP_LFP_DC : MIN_TEMP_NMC_DC;
    const int32_t temp_high_power_W =
        battery_power_by_high_temp(datalayer.battery.status.temperature_max_dC, MAX_TEMP_DC, MAX_CHG_WATTS_PER_DC);
    const int32_t temp_low_power_W =
        battery_power_by_low_temp(datalayer.battery.status.temperature_min_dC, MIN_TEMP_DC, MIN_WATTS_PER_DC);
    if (temp_high_power_W < max_charge_power_W) {
      max_charge_power_W = temp_high_power_W;
    }
    if (temp_low_power_W < max_charge_power_W) {
      max_charge_power_W = temp_low_power_W;
    }
  }

  // No SoC-based derating: the BMS limit already tapers towards full.

  if (!batteryIdentified) {
    max_charge_power_W = 0;
  }

  return max_charge_power_W > 0 ? max_charge_power_W : 0;
}

// uint32_t Mg4Battery::update_pack_max_voltage_limits() {
//   if(cell_voltage_freshness <= 0) {
//     return 0;
//   }

//   uint32_t max_voltage_limit_dV = (get_working_max_cell_voltage_mV() * datalayer.battery.info.number_of_cells) / 100;
//   uint32_t min_voltage_limit_dV = (get_working_min_cell_voltage_mV() * datalayer.battery.info.number_of_cells) / 100;

//   // Calculate the mean cell voltage based on the pack voltage
//   int32_t mean_cell_voltage_mV = (datalayer.battery.status.voltage_dV * 100) / datalayer.battery.info.number_of_cells;

//   // How far is the highest cell above the mean?
//   int32_t deviation_max_mV = datalayer.battery.status.cell_max_voltage_mV - mean_cell_voltage_mV;

//   // Calculate how much to reduce the voltage limit by to account for this
//   // deviation, to avoid overcharging the highest cell.
//   int32_t deviation_reduction_mV = deviation_max_mV * datalayer.battery.info.number_of_cells;
//   if(deviation_reduction_mV > 0) {
//       max_voltage_limit_dV -= deviation_reduction_mV / 100;
//   }
// }

static void update_soc(uint16_t soc_in_centipercent) {
  datalayer.battery.status.real_soc = soc_in_centipercent;

  uint32_t remaining_soc =
      datalayer.battery.status.real_soc > DISCHARGE_MIN_SOC ? datalayer.battery.status.real_soc - DISCHARGE_MIN_SOC : 0;
  uint32_t remaining = (datalayer.battery.info.total_capacity_Wh * remaining_soc) / (10000 - DISCHARGE_MIN_SOC);
  if (remaining > 0) {
    datalayer.battery.status.remaining_capacity_Wh = remaining;
  } else {
    datalayer.battery.status.remaining_capacity_Wh = 0;
  }
}

void Mg4Battery::
    update_values() {  //This function maps all the values fetched via CAN to the correct parameters used for modbus

  // Should be called every second

  // Sample the latest isolation resistance once per second into the ring the
  // info page dumps as a comma-separated series.
  if (iso_bcast_received && iso_bcast_valid) {
    iso_history[iso_history_head] = iso_bcast_raw;
    iso_history_head = (iso_history_head + 1) % ISO_HISTORY_SAMPLES;
    if (iso_history_count < ISO_HISTORY_SAMPLES) {
      iso_history_count++;
    }
  }

  if (temp_freshness > 0) {
    temp_freshness--;
  }
  if (bms_limit_freshness > 0) {
    bms_limit_freshness--;
  }

#ifdef MG4_AC_SNAP
  if (iso_freshness > 0) {
    iso_freshness--;
  }
#endif
  if (SNAP_IN_DRIVE) {
    snap_tick();
  } else {
#ifdef MG4_AC_SNAP
    acsnap_tick();
#else
    socfix_tick();
#endif
  }
  if (soc_freshness > 0) {
    update_soc(reported_soc());
  }
  if (cell_voltage_freshness > 0) {
    cell_voltage_freshness--;
  }
  if (soc_freshness > 0) {
    soc_freshness--;
  }

  const bool sleep_mode =
      is_sleeping() || contactorState == ContactorState::WAKING || contactorState == ContactorState::BAL_HOLD;
  if (contactorState == ContactorState::SLEEPING) {
    // The BMS is meant to be silent now, so stand in for it with the safety
    // layer's liveness counter (as a long BMS reset does), rather than let
    // EVENT_CAN_BATTERY_MISSING fault the system. Waking stops this, so a BMS
    // that never comes back is still reported.
    datalayer.battery.status.CAN_battery_still_alive = CAN_STILL_ALIVE;
  }

  if (soc_freshness <= 0 || sleep_mode) {
    // No power while shutting down, asleep, waking up or holding for balancing.
    datalayer.battery.status.max_charge_power_W = 0;
    datalayer.battery.status.max_discharge_power_W = 0;
  } else {
    datalayer.battery.status.max_charge_power_W = calculate_max_charge_power_W();
    datalayer.battery.status.max_discharge_power_W = calculate_max_discharge_power_W();
  }
}

void Mg4Battery::handle_incoming_can_frame(CAN_frame rx_frame) {
  if (contactorState == ContactorState::SLEEPING) {
    // Anything heard while sleeping is noted by sleep_tick(), never answered.
    if (sleep_rx_count == 0) {
      sleep_first_rx_id = rx_frame.ID;
    }
    if (sleep_rx_count < 0xFFFF) {
      sleep_rx_count++;
    }
  }

  if (handle_incoming_uds_can_frame(rx_frame)) {
    return;
  }

  uint16_t current_raw;
  uint32_t soc_times_ten;

  switch (rx_frame.ID) {
    case 0x12C:
      datalayer.battery.status.CAN_battery_still_alive = CAN_STILL_ALIVE;
#ifdef MG4_AC_SNAP
      // The BMS starting to talk (first frame, or after a silence) may be a wake: watch the cells.
      if (!acsnap_bms_seen || last_tick_ms - acsnap_last_12c_ms > SLEEP_SILENT_MS) {
        acsnap_wake_watch = true;
        acsnap_wake_start_ms = last_tick_ms;
        acsnap_wake_high = false;
        acsnap_wake_state = 0xFF;
      }
      acsnap_bms_seen = true;
      acsnap_last_12c_ms = last_tick_ms;
#endif

      datalayer.battery.status.voltage_dV = (((rx_frame.data.u8[8] << 4) | (rx_frame.data.u8[9] >> 4)) * 5) / 2;
      current_raw = ((rx_frame.data.u8[6] << 8) | rx_frame.data.u8[7]);
      if (current_raw <= 40000) {
        // Only allow plausible values (-1000A to +1000A)
        datalayer.battery.status.current_dA = -((current_raw - 20000) / 2);
      }

      {
        // While the BMS is starting up the cell and temperature fields are
        // all-ones (cell 0x1FFF, temp 0xFF), which would read as ~1V cells
        // and 87.5C. Skip them and let the freshness counters run down.
        uint16_t cell_min_raw = (rx_frame.data.u8[30] << 8) | rx_frame.data.u8[31];
        uint16_t cell_max_raw = (rx_frame.data.u8[32] << 8) | rx_frame.data.u8[33];
        if ((cell_min_raw >> 3) != 0x1FFF && (cell_max_raw >> 3) != 0x1FFF) {
          datalayer.battery.status.cell_min_voltage_mV = cell_min_raw / 8;
          datalayer.battery.status.cell_max_voltage_mV = cell_max_raw / 8;
          cell_voltage_freshness = 10;
#ifdef MG4_AC_SNAP
          if (acsnap_wake_watch && datalayer.battery.status.cell_max_voltage_mV >= SNAP_AC_WAKE_MV) {
            acsnap_wake_high = true;
          }
#endif
        }
      }

      // [20] contains the max temperature sensor ID
      // [21] contains the min temperature sensor ID
      if (rx_frame.data.u8[22] != 0xFF && rx_frame.data.u8[23] != 0xFF) {
        datalayer.battery.status.temperature_max_dC = ((int)rx_frame.data.u8[22] * 5) - 400;
        datalayer.battery.status.temperature_min_dC = ((int)rx_frame.data.u8[23] * 5) - 400;
        temp_freshness = 10;
      }

      break;
    case 0x159:
      // Cellvoltages/temps

      // Loop through the subframes in the message
      for (int i = 0; i < rx_frame.DLC; i += 12) {
        uint8_t length = rx_frame.data.u8[i + 3];
        if (length != 8) {
          // Unexpected length, give up
          break;
        }
        // Get the subframe address and data
        uint32_t addr = (rx_frame.data.u8[i] << 16) | (rx_frame.data.u8[i + 1] << 8) | rx_frame.data.u8[i + 2];
        const uint8_t* sub = &rx_frame.data.u8[i + 4];

        if (addr == 0x509 || addr == 0x510) {
          // Cell voltages

          uint8_t mux = sub[7];
          // 0x509 frames cover cells 1-80, 0x510 frames cover cells 81-104
          int celloffset = (addr == 0x509) ? (mux - 1) : 20 + (mux - 1);

          // Unpack the 4 cell voltages
          uint16_t c0 = (sub[0] << 5) | ((sub[1] & 0xF8) >> 3);
          uint16_t c1 = (sub[2] << 5) | ((sub[3] & 0xF8) >> 3);
          uint16_t c2 = ((sub[3] & 0x07) << 10) | (sub[4] << 2) | ((sub[5] & 0xC0) >> 6);
          uint16_t c3 = ((sub[5] & 0x1F) << 8) | sub[6];

          int idx = celloffset * 4;
          if (idx + 3 < MAX_AMOUNT_CELLS) {
            // This seemingly arbitrary ordering is guessed based on the
            // min/max cell indices given in the 12C messages.
            // The 51kWh LFP pack has the first two cells of each group of four
            // swapped in the 0x510 rows (cells 81-104), so swap them back.
            datalayer.battery.status.cell_voltages_mV[idx + 0] = (addr == 0x510) ? c3 : c2;
            datalayer.battery.status.cell_voltages_mV[idx + 1] = (addr == 0x510) ? c2 : c3;
            datalayer.battery.status.cell_voltages_mV[idx + 2] = c1;
            datalayer.battery.status.cell_voltages_mV[idx + 3] = c0;
          }
          /* We don't need temps here, we get them from 12C
        } else if (addr == 0x511) {  
          // Cell module temps are in 0x511

          uint8_t mux = sub[7];
          int module_idx = mux - 1;

          for (int j = 0; j < 6; j++) {
            int16_t temp_dC = (sub[j + 1] - 40) * 10;  // Convert from -40..215 range to dC
            int idx = (module_idx * 6) + j;
            if (idx < 12) {
              module_temperatures_dC[idx] = temp_dC;
            }
          }

          if (module_temps_received == module_idx) {
            // Record that we have valid temps for this module. Will saturate
            // at 2 once we have them all.
            module_temps_received++;
          }

          if (mux == 2 && module_temps_received == 2) {
            // Update the overall min/max temps based on the module temps once we have them all
            int16_t temp_min_dC = module_temperatures_dC[0];
            int16_t temp_max_dC = module_temperatures_dC[0];
            for (int j = 0; j < 12; j++) {
              if (module_temperatures_dC[j] < temp_min_dC) {
                temp_min_dC = module_temperatures_dC[j];
              }
              if (module_temperatures_dC[j] > temp_max_dC) {
                temp_max_dC = module_temperatures_dC[j];
              }
            }
            datalayer.battery.status.temperature_min_dC = temp_min_dC;
            datalayer.battery.status.temperature_max_dC = temp_max_dC;
            temp_freshness = 10;
          }
        */
        }
      }
      break;
    case 0x15B:
      // SoC

      //00050108001A21 01 80 00000000050508... ~10% SoC
      //00050108007B9A 49 64 00000000050508... ~60% SoC
      //                ^ ^^
      //          bits: 4 42

      soc_times_ten = ((rx_frame.data.u8[7] << 6) | (rx_frame.data.u8[8] >> 2)) & 0x3FF;
      if (soc_times_ten != 0x3FF) {
        // 0x3FF while the BMS is starting up. The contactor state below is
        // valid from the first frame, so keep decoding that regardless.
        bms_soc_centipercent = soc_times_ten * 10;
        soc_freshness = 10;
        update_soc(reported_soc());
      }

      // Precharge/contactor state, confirmed against a real vehicle
      // capture: 3=idle, 11=precharge active, 7=closed/charging. Single
      // source of truth for the contactor state machine, the
      // contactors_engaged reporting and the UDS info page.
      if ((rx_frame.data.u8[21] & 0x0F) != pack_contactors.state) {
        const bool was_precharging = pack_contactors.isPrecharging();
        pack_contactors.state = rx_frame.data.u8[21] & 0x0F;
        logging.printf("[MG4] Precharge/contactor state changed to %d\n", pack_contactors.state);
        // Where the precharge started and ended (closed, or given up).
        if (was_precharging || pack_contactors.isPrecharging()) {
          log_precharge_sample(was_precharging ? "Precharge ended" : "Precharge started");
        }
        if (was_precharging) {
          precharge_log_armed = false;
        }
      }
      pack_contactors.received = true;
#ifdef MG4_AC_SNAP
      if (acsnap_wake_watch && acsnap_wake_state == 0xFF) {
        acsnap_wake_state = pack_contactors.state;
      }
#endif

      // Reflect the pack's own contactor state on the main BE page.
      datalayer.system.status.contactors_engaged = pack_contactors.contactsEngaged();
      break;
    case 0x17E: {
      // BMS power limits. Subframe 0x503 carries the discharge limit, 0x504
      // the charge limit, each as two 11-bit copies in 0.5kW steps (always
      // equal in logs; take the lower). The current limits alongside them
      // (discharge A in 0x503, 1023 - charge A in 0x504) are power / pack
      // voltage, so aren't needed here. Only accept a frame carrying both.
      uint16_t dis = BMS_LIMIT_INVALID;
      uint16_t chg = BMS_LIMIT_INVALID;
      for (int i = 0; i + 12 <= rx_frame.DLC; i += 12) {
        if (rx_frame.data.u8[i + 3] != 8) {
          break;
        }
        uint32_t addr = (rx_frame.data.u8[i] << 16) | (rx_frame.data.u8[i + 1] << 8) | rx_frame.data.u8[i + 2];
        const uint8_t* sub = &rx_frame.data.u8[i + 4];
        if (addr == 0x503) {
          uint16_t a = (sub[2] << 3) | (sub[3] >> 5);
          uint16_t b = ((sub[3] & 0x1F) << 6) | (sub[4] >> 2);
          dis = (a == BMS_LIMIT_INVALID || b == BMS_LIMIT_INVALID) ? BMS_LIMIT_INVALID : (a < b ? a : b);
        } else if (addr == 0x504) {
          uint16_t x = ((sub[4] & 0x3F) << 5) | (sub[5] >> 3);
          uint16_t y = ((sub[5] & 0x07) << 8) | sub[6];
          chg = (x == BMS_LIMIT_INVALID || y == BMS_LIMIT_INVALID) ? BMS_LIMIT_INVALID : (x < y ? x : y);
        }
      }
      if (dis != BMS_LIMIT_INVALID && chg != BMS_LIMIT_INVALID) {
        bms_max_discharge_W = dis * BMS_LIMIT_W_PER_COUNT;
        bms_max_charge_W = chg * BMS_LIMIT_W_PER_COUNT;
        bms_limit_freshness = 10;
      }
      break;
    }
    case 0x308:
      // Pack serial (NTSC identifier): subfield 000554 has no CRC slot,
      // it carries 7 ASCII bytes + 1 index byte per frame over 4 frames.
      for (int i = 0; i + 12 <= rx_frame.DLC; i += 12) {
        if (rx_frame.data.u8[i + 3] != 8) {
          break;
        }
        uint32_t addr = (rx_frame.data.u8[i] << 16) | (rx_frame.data.u8[i + 1] << 8) | rx_frame.data.u8[i + 2];
        if (addr == 0x554) {
          const uint8_t* sub = &rx_frame.data.u8[i + 4];
          if (sub[7] < 4) {
            for (int j = 0; j < 7; j++) {
              uint8_t c = sub[j];
              ntsc_serial[sub[7] * 7 + j] = (c == 0xFF) ? 0 : (char)c;
            }
            ntsc_serial[28] = 0;
          }
        }
      }
      break;
    case 0x309:
      // 12V supply and balancing-running flag (see BAL_309_SUPPLY_PDU).
      for (int i = 0; i + 12 <= rx_frame.DLC; i += 12) {
        const uint8_t* p = &rx_frame.data.u8[i];
        if (p[3] != 8) {
          break;
        }
        const uint32_t pdu = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
        if (pdu == BAL_309_SUPPLY_PDU) {
          bms_12v_dV = p[4 + 4];
          bms_link_raw = (uint16_t)((p[4 + 6] << 8) | p[4 + 7]);
          // Log the precharge as it happens, so a failed one (P0C78-00) shows
          // whether the link rose too slowly or levelled off short of 95%.
          if (precharge_attempt_active() && bms_link_raw != LINK_309_INVALID) {
            log_precharge_sample("Precharge");
          }
        } else if (pdu == BAL_309_FLAG_PDU) {
          const bool running = (p[4 + 5] & BAL_RUNNING_BIT) != 0;
          if (bal_flag_seen && running != bal_running) {
            const int16_t dA = datalayer.battery.status.current_dA;
            const unsigned abs_dA = (unsigned)(dA < 0 ? -dA : dA);
            logging.printf("[MG4] BMS balancing %s (12V supply %u.%uV, current %s%u.%uA)\n",
                           running ? "running" : "stopped", (unsigned)(bms_12v_dV / 10), (unsigned)(bms_12v_dV % 10),
                           dA < 0 ? "-" : "", abs_dA / 10, abs_dA % 10);
          }
          bal_running = running;
          bal_flag_seen = true;
        }
      }
      break;
    case 0x689:
      // BMS debug multiplex: only the per-cell balancing slot is decoded.
      for (int i = 0; i + 12 <= rx_frame.DLC; i += 12) {
        if (rx_frame.data.u8[i + 3] != 8) {
          break;
        }
        const uint8_t* sub = &rx_frame.data.u8[i + 4];
        if (sub[0] == 0x92 && sub[1] == BAL_SLOT) {
          const uint8_t cell = sub[6];  // 1-based
          if (cell >= 1 && cell <= BAL_MAX_CELLS) {
            bal_demand[cell - 1] = (sub[2] << 8) | sub[3];
            if (cell != bal_last_cell) {
              // The walk wrapping back round ends a sweep.
              if (cell < bal_last_cell) {
                bal_sweep_complete();
              }
              bal_last_cell = cell;
            }
          }
        }
      }
      break;
    case 0x30B:
      // Isolation resistance, subfield 000519 bytes 3-4: the same value as
      // PID 0xB045 (lower of the two sides, 500 ohm/count). Bit 14 set means
      // invalid (0x7FFF); 0x3FFF is valid but at full scale.
      for (int i = 0; i + 12 <= rx_frame.DLC; i += 12) {
        if (rx_frame.data.u8[i + 3] != 8) {
          break;
        }
        uint32_t addr = (rx_frame.data.u8[i] << 16) | (rx_frame.data.u8[i + 1] << 8) | rx_frame.data.u8[i + 2];
        if (addr == 0x519) {
          const uint8_t* sub = &rx_frame.data.u8[i + 4];
          record_isolation((sub[3] << 8) | sub[4]);
        }
      }
      break;
    case 0x4E1:
      // BMS NM frame, b7 = partial network: 0x01 default, else a charge session.
      if (rx_frame.DLC >= 8 && (rx_frame.data.u8[7] != bms_pn || !bms_pn_received)) {
        bms_pn = rx_frame.data.u8[7];
        bms_pn_received = true;
        logging.printf("[MG4] BMS PN %02X: %s\n", bms_pn, bms_mode_label());
      }
      break;
    default:
      break;
  }
}

void Mg4Battery::record_isolation(uint16_t v) {
  iso_bcast_received = true;
  iso_bcast_valid = !(v & 0x4000);
  iso_bcast_raw = v & 0x3FFF;
#ifdef MG4_AC_SNAP
  iso_freshness = 5;
  // AC snap: classify every frame. Bit 14 = no result (neutral), else good from
  // SNAP_AC_ISO_BAD_BELOW counts up (0x3FFF = full scale), bad below.
  const bool new_reading = v != iso_prev_raw;
  iso_prev_raw = v;
  if (!iso_bcast_valid) {
    iso_good_in_cycle = 0;
  } else if (iso_bcast_raw < SNAP_AC_ISO_BAD_BELOW) {
    iso_good_in_cycle = 0;
    if (acsnap == AcSnap::SWITCHING && !acsnap_iso_bad) {
      acsnap_iso_bad = true;
      acsnap_iso_bad_raw = iso_bcast_raw;
    }
  } else if (new_reading && iso_good_in_cycle < 255) {
    iso_good_in_cycle++;
  }
#endif
  if (!iso_bcast_valid || !pack_contactors.received) {
    return;
  }
  // Precharge and the other transient states count as neither.
  uint16_t* min_raw = nullptr;
  if (pack_contactors.isClosed()) {
    min_raw = &iso_min_closed_raw;
  } else if (pack_contactors.state == 3) {
    min_raw = &iso_min_open_raw;
  }
  if (min_raw && iso_bcast_raw < *min_raw) {
    *min_raw = iso_bcast_raw;
  }
}

bool Mg4Battery::bms_closed() const {
  return pack_contactors.received && pack_contactors.state == 7;
}

bool Mg4Battery::bms_driving() const {
  return bms_closed() && bms_pn_received && bms_pn == NM_PN_DEFAULT;
}

bool Mg4Battery::bms_charging() const {
  return bms_pn_received && bms_pn != NM_PN_DEFAULT;
}

const char* Mg4Battery::bms_mode_label() const {
  if (!bms_pn_received) {
    return "unknown (no 0x4E1 yet)";
  }
  if (bms_charging()) {
    switch (bms_pn) {
      case 0x13:
        return "AC charge";
      case 0x04:
        return "DC charge";
      case 0x20:
        return "V2L";
      default:
        return "charge (unrecognised PN)";
    }
  }
  return bms_driving() ? "drive" : "idle";
}

// How long to wait for the contactor status on boot, before we start sending.
// Allows us to keep contactors closed during BE reboots.
static constexpr unsigned long CONTACTOR_STARTUP_GRACE_MS = 5000;  // max wait for the first 0x15B state

// Patch the 047 and 08A frames in place from the free-running sequencer.
// Rolling counters come from the absolute tick (never reset, so they never
// jump on state changes). Every other signal comes from time-in-sequence
// (tick - mg4_seq_start) with its own thresholds when CLOSING, or from a
// steady held level when CLOSED/OPENING.
void Mg4Battery::update_047_08a() {
  uint16_t voltage_dV = datalayer.battery.status.voltage_dV;

  // 0x047 VAL12 plateau tracks the live pack voltage (0.4 x voltage_dV).
  uint32_t target = ((uint32_t)voltage_dV * 2u) / 5u;
  if (target < 45) {
    target = 45;
  } else if (target > 0xFFF) {
    target = 0xFFF;
  }

  uint32_t tick = mg4_seq_tick;
  uint32_t elapsed = tick - mg4_seq_start;

  uint16_t val12;
  uint8_t request;
  uint8_t flag;
  uint8_t level;
  if (contactorState == ContactorState::CLOSED) {
    val12 = (uint16_t)target;
    request = 0x21;
    flag = 0x00;
    level = 0x40;
  } else if (contactorState == ContactorState::OPENING || contactorState == ContactorState::BAL_HOLD ||
             (contactorState == ContactorState::SHUTTING_DOWN && shutdown_phase == ShutdownPhase::OPEN_HOLD)) {
    val12 = 45;
    request = 0x00;
    flag = 0x00;
    level = 0x00;
  } else if (contactorState == ContactorState::SHUTTING_DOWN) {
    // The car's graceful open: request 0x01 with level 0x40 -> 0x20 after
    // 0.2s, then request 0x00 with level still 0x20 until the pack opens.
    val12 = (uint16_t)target;
    flag = 0x00;
    if (shutdown_phase == ShutdownPhase::HOLD) {
      request = 0x01;
      level = (tick - shutdown_phase_start < SHUTDOWN_LEVEL_T) ? 0x40 : 0x20;
    } else {
      request = 0x00;
      level = 0x20;
    }
  } else if (contactorState == ContactorState::WAKING) {
    // The car's power-up: request 0x03 (flag 0x04 on the first frame only)
    // for ~2s, then 0x00, all at idle levels.
    val12 = 45;
    request = (elapsed < WAKE_REQ03_T) ? 0x03 : 0x00;
    flag = (elapsed == 0) ? 0x04 : 0x00;
    level = 0x00;
  } else {
    // CLOSING (WAITING/SLEEPING never reach here): each signal follows its own
    // schedule from sequence start, saturating at its final level.
    val12 = (elapsed < SEQ_VAL12_STEP) ? 45 : (uint16_t)target;
    request = seq_08a_request(elapsed);
    flag = seq_08a_flag(elapsed);
    level = seq_08a_level(elapsed);
  }

  uint8_t* f47 = MG4_047_FD.data.u8;
  uint8_t cnt = seq_cnt15(tick, 0xF0, SEQ_FAST_CNT_PHASE);
  f47[5] = cnt;
  f47[9] = (uint8_t)(val12 >> 4);                    // VAL12 high 8 bits
  f47[10] = (uint8_t)(((val12 & 0xF) << 4) | 0x0C);  // VAL12 low 4 bits + static 0xC nibble
  f47[4] = mg4_crc8(&f47[5]);
  f47[17] = cnt;
  f47[16] = mg4_crc8(&f47[17]);

  uint8_t* f8a = MG4_08A_FD.data.u8;
  f8a[5] = seq_cnt15(tick, 0x30, SEQ_FAST_CNT_PHASE);
  f8a[4] = mg4_crc8(&f8a[5]);
  f8a[17] = seq_cnt15(tick, 0x40, SEQ_FAST_CNT_PHASE);
  f8a[19] = request;
  f8a[20] = flag;
  f8a[16] = mg4_crc8(&f8a[17]);
  f8a[30] = level;
  // Last subfield has no CRC
}

// 0x169 PDU 0x010002 (see DRIVE_MODE_FRAMES): static apart from its counter
// and CRC, sent every 20ms alongside 0x047/0x08A.
void Mg4Battery::update_169() {
  uint8_t* f = MG4_169_FD.data.u8;
  // Bits 7-6 keep the BMS awake: firmware 43A12430R9 remembers the last value
  // it received, so with 0x88 it never sleeps once we go silent (emulated).
  f[7] = qb_release ? 0x08 : 0x88;
  f[5] = cnt169;
  f[4] = mg4_crc8(&f[5]);
  cnt169 = (cnt169 + 1) % 15;
}

// Patch the 313 and 314 frames in place from the free-running sequencer.
// Must be called after mg4_seq_tick was incremented for the paired fast
// frame, so slow_abs/slow_elapsed derive from the post-increment tick exactly
// like the legacy (index+1)/10 derivation.
void Mg4Battery::update_313_314() {
  uint16_t voltage_dV = datalayer.battery.status.voltage_dV;
  uint8_t* f13 = MG4_313_FD.data.u8;

  uint32_t tick_after = mg4_seq_tick;
  uint32_t slow_abs = tick_after / 10u;
  uint32_t slow_elapsed = (tick_after - mg4_seq_start) / 10u;

  uint8_t stat;
  uint16_t vala;
  uint16_t valc;
  uint16_t val16;
  uint8_t val314;
  uint8_t hi314;
  uint8_t ramp314;
  // The graceful shutdown holds the closed levels until the pack has opened,
  // and waking and the balance hold run at the open (idle) levels.
  const bool shutting_down = contactorState == ContactorState::SHUTTING_DOWN;
  const bool closed_levels =
      contactorState == ContactorState::CLOSED || (shutting_down && shutdown_phase != ShutdownPhase::OPEN_HOLD);
  const bool open_levels = contactorState == ContactorState::OPENING || contactorState == ContactorState::WAKING ||
                           contactorState == ContactorState::BAL_HOLD ||
                           (shutting_down && shutdown_phase == ShutdownPhase::OPEN_HOLD);
  if (closed_levels) {
    stat = 0x05;
    vala = SEQ_313_VALA_MAX;
    valc = SEQ_313_VALC_MAX;
    ramp314 = SEQ_314_RAMP_MAX;
    val314 = 0x57;
    hi314 = 0x08;
  } else if (open_levels) {
    stat = 0x01;
    vala = 0;
    valc = 0;
    ramp314 = 0;
    val314 = 0x02;
    hi314 = 0xC8;
  } else {
    // CLOSING: each slow signal follows its own schedule, saturating.
    stat = seq_313_stat(slow_elapsed);
    vala = mg4_ramp((int)slow_elapsed, SEQ_313_RAMP_START, SEQ_313_RAMP_END, SEQ_313_VALA_MAX);
    valc = mg4_ramp((int)slow_elapsed, SEQ_313_RAMP_START, SEQ_313_RAMP_END, SEQ_313_VALC_MAX);
    ramp314 = (uint8_t)mg4_ramp((int)slow_elapsed, SEQ_314_RAMP_START, SEQ_314_RAMP_END, SEQ_314_RAMP_MAX);
    val314 = seq_314_val(slow_elapsed);
    hi314 = seq_314_hi(slow_elapsed);
  }

  bool ac_frames = !DRIVE_MODE_FRAMES;
  if (DRIVE_MODE_FRAMES) {
    stat = 0x01;  // the driving car's value; 3/5 (and b5 = 0xF2) mean AC charge
  }
#ifdef MG4_AC_SNAP
  if (acsnap_ac_frames()) {
    // The AC-switch snap: the AC charge values with the car's close status sequence.
    const uint32_t t = tick_after - acsnap_switch_tick;
    stat = t < SNAP_AC_STAT3_T ? 0x01 : t < SNAP_AC_STAT5_T ? 0x03 : 0x05;
    ac_frames = true;
  }
#endif
  f13[5] = seq_cnt15(slow_abs, 0xF0, SEQ_SLOW_CNT_PHASE);
  f13[9] = ac_frames ? 0xF2 : 0xF0;
  f13[10] = stat;
  f13[4] = mg4_crc8(&f13[5]);

  // VALA and VALC share one ramp shape but different magnitudes.
  f13[18] = (uint8_t)vala;
  f13[20] = (uint8_t)(0x80 | (valc >> 4));          // static hi nibble 8 + VALC hi nibble
  f13[21] = (uint8_t)(((valc & 0xF) << 4) | 0x08);  // VALC lo nibble + static lo nibble 8

  // VAL16 plateau tracks the live pack voltage (5 x voltage_dV, 12.5x the
  // 0x047 VAL12). In CLOSING it follows the legacy sampled step
  // ((slow-2)*10 < 252 ? idle : live); otherwise it holds its steady level.
  uint32_t target16 = (uint32_t)voltage_dV * 5u;
  if (target16 < 562) {
    target16 = 562;
  } else if (target16 > 0xFFFF) {
    target16 = 0xFFFF;
  }
  if (closed_levels) {
    val16 = (uint16_t)target16;
  } else if (open_levels) {
    val16 = 562;
  } else {
    uint32_t t16 = (slow_elapsed > 2) ? (slow_elapsed - 2u) * 10u : 0u;
    val16 = (t16 < SEQ_VAL12_STEP) ? 562 : (uint16_t)target16;
  }
  f13[29] = seq_cnt15(slow_abs, 0x30, SEQ_SLOW_CNT_PHASE);
  f13[32] = (uint8_t)(val16 >> 8);
  f13[33] = (uint8_t)val16;
  f13[28] = mg4_crc8(&f13[29]);

  uint8_t* f14 = MG4_314_FD.data.u8;
  f14[5] = seq_cnt15(slow_abs, 0x40, SEQ_SLOW_CNT_PHASE);
  f14[6] = val314;
  f14[7] = hi314;
  f14[4] = mg4_crc8(&f14[5]);
  f14[17] = seq_cnt15(slow_abs, 0x70, SEQ_SLOW_CNT_PHASE);
  f14[18] = ramp314;
  f14[16] = mg4_crc8(&f14[17]);
}

void Mg4Battery::reset_reclose_tracker() {
  reclose_count = 0;
  reclose_pos = 0;
  if (reclose_blocked) {
    reclose_blocked = false;
    clear_event(EVENT_CONTACTOR_RECLOSE_FAULT, battery_index);
    logging.printf("[MG4] Reclose fault cleared\n");
  }
}

// Have the contactors cycled too many times within the reclose window?
bool Mg4Battery::record_contactor_reclose(unsigned long now_ms) {
  reclose_times[reclose_pos] = now_ms;
  reclose_pos = (reclose_pos + 1) % RECLOSE_TRIP_COUNT;
  if (reclose_count < RECLOSE_TRIP_COUNT) {
    reclose_count++;
  }
  if (reclose_count < RECLOSE_TRIP_COUNT) {
    return false;
  }
  // Return true if the most recent reclose falls within the reclose window (ie,
  // happened too quickly)
  return (now_ms - reclose_times[reclose_pos]) <= RECLOSE_WINDOW_MS;
}

// Is a precharge under way: the pack precharging (which also covers one left
// over from before a BE reboot), or us closing and the pack not yet having
// given up on this attempt?
bool Mg4Battery::precharge_attempt_active() {
  const bool closing = contactorState == ContactorState::CLOSING;
  if (closing && !precharge_log_was_closing) {
    precharge_log_armed = true;  // a new close attempt
  }
  precharge_log_was_closing = closing;
  return pack_contactors.isPrecharging() || (closing && precharge_log_armed);
}

// One log line: the BMS's link voltage (0x309) as a share of its pack voltage
// (0x12C), and the pack current, also from 0x12C.
void Mg4Battery::log_precharge_sample(const char* what) {
  const uint32_t pack_dV = datalayer.battery.status.voltage_dV;
  const int16_t dA = datalayer.battery.status.current_dA;
  const unsigned abs_dA = (unsigned)(dA < 0 ? -dA : dA);
  const char* sign = dA < 0 ? "-" : "";
  if (bms_link_raw == LINK_309_INVALID) {
    logging.printf("[MG4] %s: link not measured, pack %u.%uV, current %s%u.%uA\n", what, (unsigned)(pack_dV / 10),
                   (unsigned)(pack_dV % 10), sign, abs_dA / 10, abs_dA % 10);
    return;
  }
  const uint32_t link_cV = (uint32_t)bms_link_raw * 25;  // 0.25V/bit
  if (pack_dV == 0) {
    logging.printf("[MG4] %s: link %u.%02uV, pack voltage unknown, current %s%u.%uA\n", what, (unsigned)(link_cV / 100),
                   (unsigned)(link_cV % 100), sign, abs_dA / 10, abs_dA % 10);
    return;
  }
  const uint32_t permille = (link_cV * 100u) / pack_dV;  // link_cV / (pack_dV * 10) * 1000
  logging.printf("[MG4] %s: link %u.%02uV (%u.%u%% of pack %u.%uV, needs 95%%), current %s%u.%uA\n", what,
                 (unsigned)(link_cV / 100), (unsigned)(link_cV % 100), (unsigned)(permille / 10),
                 (unsigned)(permille % 10), (unsigned)(pack_dV / 10), (unsigned)(pack_dV % 10), sign, abs_dA / 10,
                 abs_dA % 10);
}

bool Mg4Battery::is_sleeping() {
  return sleep_requested || contactorState == ContactorState::SHUTTING_DOWN ||
         contactorState == ContactorState::SLEEPING;
}

// Has the pack current been below SHUTDOWN_IDLE_DA, measured recently? Stale
// readings count as not idle, so the shutdown never requests open blind.
bool Mg4Battery::shutdown_current_idle() const {
  const int16_t current_dA = datalayer.battery.status.current_dA;
  return cell_voltage_freshness > 0 && current_dA < SHUTDOWN_IDLE_DA && current_dA > -SHUTDOWN_IDLE_DA;
}

void Mg4Battery::begin_shutdown() {
  // Step 0: no more power, effective immediately rather than at the next
  // update_values(), which also keeps them at 0 from here on.
  datalayer.battery.status.max_charge_power_W = 0;
  datalayer.battery.status.max_discharge_power_W = 0;
  sleep_abort_reason = nullptr;
  wake_requested = false;
  shutdown_phase_start = mg4_seq_tick;
  // An open pack (or one we never talked to) skips straight to the final
  // open hold; anything that may be closed goes through the full sequence.
  const bool may_be_closed = contactorState == ContactorState::CLOSED || contactorState == ContactorState::CLOSING ||
                             pack_contactors.isClosed() || pack_contactors.isPrecharging();
  shutdown_phase = may_be_closed ? ShutdownPhase::HOLD : ShutdownPhase::OPEN_HOLD;
  logging.printf("[MG4] Sleep requested, shutting down%s\n", may_be_closed ? "" : " (already open)");
  contactorState = ContactorState::SHUTTING_DOWN;
}

void Mg4Battery::abort_shutdown(ContactorState next, const char* reason) {
  logging.printf("[MG4] Sleep aborted: %s\n", reason);
  sleep_abort_reason = reason;
  if (bal_cycle != BalCycle::OFF) {
    end_bal_cycle("sleep aborted: %s", reason);
  }
  wake_requested = false;
  contactorWaitStartMillis = 0;
  mg4_seq_start = mg4_seq_tick;
  contactorState = next;
}

// Called every 10ms tick while SLEEPING: notes when the BMS goes quiet, and
// any later traffic from it (a self-wake), without ever answering it.
void Mg4Battery::sleep_tick(unsigned long currentMillis) {
  if (sleep_rx_count > 0) {
    if (sleep_bms_silent) {
      sleep_self_wakes++;
      logging.printf("[MG4] BMS woke while sleeping: first ID 0x%03lX, %lus into sleep\n",
                     (unsigned long)sleep_first_rx_id, (currentMillis - sleep_start_ms) / 1000);
      sleep_bms_silent = false;
      // It stores a new shutdown time when it sleeps again, so the balance
      // cycle's delay restarts from the next silence.
      bal_wake_armed = false;
      bal_noisy_since_ms = currentMillis;
    }
    sleep_last_rx_ms = currentMillis;
    sleep_rx_count = 0;
  } else if (!sleep_bms_silent && currentMillis - sleep_last_rx_ms >= SLEEP_SILENT_MS) {
    sleep_bms_silent = true;
    if (!sleep_ever_silent) {
      sleep_ever_silent = true;
      sleep_silent_after_ms = sleep_last_rx_ms - sleep_start_ms;
      logging.printf("[MG4] BMS silent, last frame %lums into sleep\n", sleep_silent_after_ms);
    } else {
      logging.printf("[MG4] BMS silent again, %lus into sleep\n", (currentMillis - sleep_start_ms) / 1000);
    }
    if (bal_cycle == BalCycle::SLEEP || bal_cycle == BalCycle::QUICK) {
      // Counted from the last frame heard, when the BMS shut down.
      bal_wake_at_ms = sleep_last_rx_ms + (bal_cycle == BalCycle::QUICK ? QB_SLEEP_MS : BAL_CYCLE_SLEEP_MS);
      bal_wake_armed = true;
      logging.printf("[MG4] Balance cycle: waking in %lus\n", (bal_wake_at_ms - currentMillis) / 1000);
    }
  }
}

// Tick function for the contactor state machine.
void Mg4Battery::contactor_state_tick(unsigned long currentMillis) {
  const bool open_requested = (datalayer.system.status.system_status == FAULT);

  if (balance_cycle_requested) {
    balance_cycle_requested = false;
    if (bal_cycle == BalCycle::OFF) {
      start_bal_cycle();
    }
  }
  if (balance_stop_requested) {
    balance_stop_requested = false;
    if (bal_cycle != BalCycle::OFF) {
      // Back to normal operation, as Wake would.
      end_bal_cycle("stopped by user");
      if (contactorState == ContactorState::BAL_HOLD) {
        leave_bal_hold();
      } else if (contactorState == ContactorState::SHUTTING_DOWN || contactorState == ContactorState::SLEEPING) {
        wake_requested = true;
      }
    }
  }
  if (sleep_requested) {
    sleep_requested = false;
    if (bal_cycle != BalCycle::OFF) {
      // Shut down and stay asleep.
      end_bal_cycle("cancelled by Sleep");
    }
    if (contactorState != ContactorState::SHUTTING_DOWN && contactorState != ContactorState::SLEEPING) {
      begin_shutdown();
    }
  }
  if (wake_requested && (bal_cycle == BalCycle::SLEEP || (bal_cycle == BalCycle::QUICK && is_sleeping()))) {
    end_bal_cycle("cancelled by Wake");
  }
  if (wake_requested && contactorState != ContactorState::SHUTTING_DOWN && contactorState != ContactorState::SLEEPING) {
    // Nothing to wake. (While shutting down, it is handled below.)
    wake_requested = false;
  }

  // An explicit manual equipment stop resets the reclose tracker.
  const bool equipment_stop = datalayer.system.info.equipment_stop_active;
  if (equipment_stop != last_equipment_stop) {
    last_equipment_stop = equipment_stop;
    reset_reclose_tracker();
  }

  // Startup grace for riding through an already-closed pack while the battery
  // is not yet identified. If it expires, the battery will be commanded
  // open/closed regardless of its present state.
  const bool startup_grace_expired = (contactorWaitStartMillis != 0)
                                         ? (currentMillis - contactorWaitStartMillis >= CONTACTOR_STARTUP_GRACE_MS)
                                         : (currentMillis >= CONTACTOR_STARTUP_GRACE_MS);

  switch (contactorState) {
    case ContactorState::WAITING_FOR_PACK:
      // We don't know the current pack state yet.

      if (open_requested) {
        // If an open is requested, we should proceed with that immediately.
        logging.printf("[MG4] Req open\n");
        reset_reclose_tracker();
        mg4_seq_start = mg4_seq_tick;
        contactorState = ContactorState::OPENING;
      } else if (pack_contactors.received || currentMillis - contactorWaitStartMillis >= CONTACTOR_STARTUP_GRACE_MS) {
        // We now know the pack state, or have given up waiting for it.
        if (pack_contactors.isClosed()) {
          if (batteryIdentified) {
            // Pack contactors were already closed (eg, we rebooted without opening them).
            // Keep them closed.
            contactorWaitStartMillis = 0;
            logging.printf("[MG4] Stay closed\n");
            clear_event(EVENT_CONTACTOR_OPEN, battery_index);
            mg4_seq_start = mg4_seq_tick;
            contactorState = ContactorState::CLOSED;
          } else if (!startup_grace_expired) {
            // We haven't yet identified the battery, but the contactors were
            // already closed at boot, so keep them closed until the grace
            // period expires.
            if (contactorWaitStartMillis == 0) {
              // Start the wait timer for the grace period if needed.
              contactorWaitStartMillis = currentMillis;
            }
            logging.printf("[MG4] Remaining closed\n");
            clear_event(EVENT_CONTACTOR_OPEN, battery_index);
            mg4_seq_start = mg4_seq_tick;
            contactorState = ContactorState::CLOSED;
          } else {
            // Grace period expired and we still don't know the battery
            // identity. Open contactors.
            logging.printf("[MG4] No ID, opening\n");
            mg4_seq_start = mg4_seq_tick;
            contactorState = ContactorState::OPENING;
          }
        } else {
          if (batteryIdentified) {
            // Pack contactors are open, start the closing sequencer from its start.
            contactorWaitStartMillis = 0;
            logging.printf("[MG4] Closing\n");
            mg4_seq_start = mg4_seq_tick;
            contactorState = ContactorState::CLOSING;
          } else if (!pack_contactors.received && startup_grace_expired) {
            // Both ID and contactor state is still unknown, force contactors
            // open.
            logging.printf("[MG4] Unknown state and ID, opening\n");
            mg4_seq_start = mg4_seq_tick;
            contactorState = ContactorState::OPENING;
          } else {
            // Stay in this state until we identify the pack.
            if (contactorWaitStartMillis == 0) {
              // Start the grace period timer if necessary.
              contactorWaitStartMillis = currentMillis;
            }
          }
        }
      } else if (contactorWaitStartMillis == 0) {
        // Start the grace period timer if necessary.
        contactorWaitStartMillis = currentMillis;
      }
      break;

    case ContactorState::CLOSING:
      // Driving the close sequencer (signals follow their own schedules
      // from mg4_seq_start, saturating at the final levels).

      if (open_requested) {
        // Open was requested, abort!
        logging.printf("[MG4] Req open\n");
        reset_reclose_tracker();
        mg4_seq_start = mg4_seq_tick;
        contactorState = ContactorState::OPENING;
      } else if (!batteryIdentified) {
        // Must not close from open while unidentified.
        logging.printf("[MG4] No ID, close aborted\n");
        mg4_seq_start = mg4_seq_tick;
        contactorState = ContactorState::OPENING;
      } else if (pack_contactors.isClosed()) {
        // The sequence has worked, the pack has closed. Any earlier surprise
        // open is resolved. We'll now stay in the closed state.
        clear_event(EVENT_CONTACTOR_OPEN, battery_index);
        contactorState = ContactorState::CLOSED;
      }
      break;

    case ContactorState::CLOSED:
      // The contactors are (presumably) currently closed. Holds the
      // closed signal levels; the free-running tick keeps counters alive.

      if (open_requested) {
        // Open requested, do that immediately.
        logging.printf("[MG4] Req open\n");
        reset_reclose_tracker();
        mg4_seq_start = mg4_seq_tick;
        contactorState = ContactorState::OPENING;
      } else if (!batteryIdentified && startup_grace_expired) {
        // We were staying closed over a reboot, but didn't identify the pack in
        // time. Open contactors.
        logging.printf("[MG4] No ID, opening\n");
        mg4_seq_start = mg4_seq_tick;
        contactorState = ContactorState::OPENING;
      } else if (pack_contactors.received && !pack_contactors.isClosed()) {
        // Contactors opened unexpectedly.
        if (batteryIdentified) {
          set_event(EVENT_CONTACTOR_OPEN, 0, battery_index);
          if (record_contactor_reclose(currentMillis)) {
            // The pack keeps opening by itself (e.g. HV isolation fault):
            // stop wearing out the contactors, hold open and raise a fatal
            // event. Only a manual open/close clears this latch.
            logging.printf("[MG4] Reclose fault, stay open\n");
            reclose_blocked = true;
            mg4_seq_start = mg4_seq_tick;
            contactorState = ContactorState::OPENING;
            set_event(EVENT_CONTACTOR_RECLOSE_FAULT, RECLOSE_TRIP_COUNT, battery_index);
          } else {
            // Try to reclose them by restarting the closing sequencer.
            logging.printf("[MG4] Opened, reclosing\n");
            mg4_seq_start = mg4_seq_tick;
            contactorState = ContactorState::CLOSING;
          }
        } else {
          // Must not reclose while unidentified.
          set_event(EVENT_CONTACTOR_OPEN, 0, battery_index);
          logging.printf("[MG4] Opened, no ID\n");
          mg4_seq_start = mg4_seq_tick;
          contactorState = ContactorState::OPENING;
        }
      }
      break;

    case ContactorState::OPENING:
      // Holds the open signal levels to open contactors and keep them open.

      // If close was requested, only proceed if we've identified the pack and
      // reclose is not blocked.
      if (!open_requested && batteryIdentified && !reclose_blocked) {
        logging.printf("[MG4] Req close\n");
        contactorWaitStartMillis = 0;
        contactorState = ContactorState::WAITING_FOR_PACK;
      }
      break;

    case ContactorState::SHUTTING_DOWN: {
      // The car's graceful open (see update_047_08a), then SLEEPING.
      const uint32_t t = mg4_seq_tick - shutdown_phase_start;
      if (open_requested && shutdown_phase != ShutdownPhase::OPEN_HOLD) {
        // A fault must open immediately, as it does from any other state.
        reset_reclose_tracker();
        abort_shutdown(ContactorState::OPENING, "fault, opened immediately");
        break;
      }
      switch (shutdown_phase) {
        case ShutdownPhase::HOLD:
          if (wake_requested) {
            // Not asked to open yet: just go back to normal operation.
            abort_shutdown(ContactorState::WAITING_FOR_PACK, "cancelled by Wake");
          } else if (t >= SHUTDOWN_HOLD_T && shutdown_current_idle()) {
            logging.printf("[MG4] Shutdown: current idle, requesting open\n");
            shutdown_phase = ShutdownPhase::REQUEST_OPEN;
            shutdown_phase_start = mg4_seq_tick;
          } else if (t >= SHUTDOWN_HOLD_MAX_T) {
            // Never request open under load from here: back to normal
            // operation rather than opening the contactors under current.
            abort_shutdown(ContactorState::WAITING_FOR_PACK, "current did not fall below 1A");
          }
          break;
        case ShutdownPhase::REQUEST_OPEN:
          if (pack_contactors.received && pack_contactors.state == 3) {
            logging.printf("[MG4] Shutdown: pack open after %lums\n", (unsigned long)t * 10);
            shutdown_phase = ShutdownPhase::OPEN_HOLD;
            shutdown_phase_start = mg4_seq_tick;
          } else if (t >= SHUTDOWN_OPEN_TIMEOUT_T) {
            // Current is already idle here, so the existing hard open is safe.
            abort_shutdown(ContactorState::OPENING, "pack did not report open, hard open");
          }
          break;
        case ShutdownPhase::OPEN_HOLD:
          if (bal_cycle == BalCycle::QUICK && !qb_open_hold_done(t)) {
            break;  // clock not written yet, or the shutdown was abandoned
          }
          if (t >= SHUTDOWN_OPEN_HOLD_T) {
            logging.printf("[MG4] Sleeping, all transmission stopped\n");
            sleep_start_ms = currentMillis;
            sleep_last_rx_ms = currentMillis;
            sleep_silent_after_ms = 0;
            sleep_ever_silent = false;
            sleep_bms_silent = false;
            sleep_self_wakes = 0;
            sleep_rx_count = 0;
            bal_wake_armed = false;
            bal_noisy_since_ms = currentMillis;
            contactorState = ContactorState::SLEEPING;
          }
          break;
      }
      break;
    }

    case ContactorState::SLEEPING:
      // Silent: transmit_can() sends nothing, and faults are ignored since the
      // pack is already open. The user's wake, or a balance cycle's timer, ends
      // this.
      if (bal_cycle == BalCycle::SLEEP || bal_cycle == BalCycle::QUICK) {
        const unsigned long silence_timeout_ms =
            bal_cycle == BalCycle::QUICK ? QB_SILENCE_TIMEOUT_MS : BAL_SILENCE_TIMEOUT_MS;
        if (bal_wake_armed && (long)(currentMillis - bal_wake_at_ms) >= 0) {
          logging.printf("[MG4] Balance cycle: sleep done, waking\n");
          wake_requested = true;
        } else if (!sleep_bms_silent && currentMillis - bal_noisy_since_ms >= silence_timeout_ms) {
          // Its RTC sleep would not be valid anyway: back to normal operation.
          end_bal_cycle("BMS did not sleep (still talking after %lus)", silence_timeout_ms / 1000);
          wake_requested = true;
        }
      }
      if (wake_requested) {
        wake_requested = false;
        logging.printf("[MG4] Wake requested after %lus asleep\n", (currentMillis - sleep_start_ms) / 1000);
        if (bal_have_sum) {
          logging.printf("[MG4] Balancing remaining before sleep: %lu min in total\n", (unsigned long)bal_last_sum);
        }
        bal_reset();
        // Wait for a fresh pack state rather than trusting the pre-sleep one.
        pack_contactors.received = false;
        mg4_seq_start = mg4_seq_tick;
        contactorState = ContactorState::WAKING;
      }
      break;

    case ContactorState::WAKING:
      // Car-style power-up pattern (see update_047_08a) until it has run its
      // course and the BMS has reported its contactor state again. Then the
      // normal identify/close logic takes over, or BAL_HOLD in a balance
      // cycle. If the BMS never answers we stay here, transmitting, and the
      // usual missing-battery event fires.
      if (mg4_seq_tick - mg4_seq_start >= WAKE_REQ03_T && pack_contactors.received) {
        logging.printf("[MG4] BMS awake\n");
        if (bal_cycle == BalCycle::SLEEP) {
          enter_bal_hold(currentMillis);
        } else {
          contactorWaitStartMillis = 0;
          contactorState = ContactorState::WAITING_FOR_PACK;
        }
      }
      break;

    case ContactorState::BAL_HOLD:
      // Open levels, never closing, until the BMS has finished balancing.
      if (open_requested) {
        end_bal_cycle("cancelled by fault");
        reset_reclose_tracker();
        mg4_seq_start = mg4_seq_tick;
        contactorState = ContactorState::OPENING;
      } else {
        bal_hold_tick(currentMillis);
      }
      break;
  }
}

void Mg4Battery::start_bal_cycle() {
  logging.printf("[MG4] Balance cycle started\n");
  bal_cycle = BalCycle::SLEEP;
  bal_cycle_result[0] = '\0';
  bal_wake_armed = false;
  // A pack that is already asleep counts its delay from its last frame.
  if (contactorState == ContactorState::SLEEPING) {
    bal_noisy_since_ms = last_tick_ms;
    if (sleep_bms_silent) {
      bal_wake_at_ms = sleep_last_rx_ms + BAL_CYCLE_SLEEP_MS;
      bal_wake_armed = true;
    }
  } else if (contactorState == ContactorState::BAL_HOLD) {
    // Unreachable (a cycle is already running there), but never strand it.
    leave_bal_hold();
    begin_shutdown();
  } else if (contactorState != ContactorState::SHUTTING_DOWN) {
    begin_shutdown();
  }
}

// Records the outcome and returns to OFF. The caller moves the state machine
// on (BAL_HOLD has to be left with leave_bal_hold()).
void Mg4Battery::end_bal_cycle(const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  if (bal_cycle == BalCycle::QUICK) {
    vsnprintf(qb_result, sizeof(qb_result), fmt, args);
    va_end(args);
    logging.printf("[MG4] Quick balance ended: %s\n", qb_result);
    qb_end_ms = last_tick_ms;
    bal_cycle = BalCycle::OFF;
    bal_wake_armed = false;
    qb_step = QbStep::IDLE;
    qb_release = false;
    return;
  }
  vsnprintf(bal_cycle_result, sizeof(bal_cycle_result), fmt, args);
  va_end(args);
  logging.printf("[MG4] Balance cycle ended: %s\n", bal_cycle_result);
  bal_cycle = BalCycle::OFF;
  bal_wake_armed = false;
}

void Mg4Battery::enter_bal_hold(unsigned long now_ms) {
  logging.printf("[MG4] Balance cycle: holding open for balancing\n");
  bal_cycle = BalCycle::HOLD;
  bal_hold_start_ms = now_ms;
  bal_sleep_checked = false;
  bal_hold_sweeps = bal_sweep_count;
  bal_hold_have_sum = false;
  bal_hold_prev_sum = 0;
  bal_stall_sweeps = 0;
  mg4_seq_start = mg4_seq_tick;
  contactorState = ContactorState::BAL_HOLD;
}

void Mg4Battery::leave_bal_hold() {
  // The normal identify/close logic takes over.
  contactorWaitStartMillis = 0;
  mg4_seq_start = mg4_seq_tick;
  contactorState = ContactorState::WAITING_FOR_PACK;
}

void Mg4Battery::bal_hold_tick(unsigned long now_ms) {
  if (now_ms - bal_hold_start_ms >= BAL_HOLD_MAX_MS) {
    end_bal_cycle("time limit (%luh)", BAL_HOLD_MAX_MS / 3600000);
    leave_bal_hold();
    return;
  }

  const uint8_t g = BAL_GATE_PAGE - 1;
  if (!bal_sleep_checked && bal_page_seen[g]) {
    const uint32_t sleep_s = bal_page[g][0];
    if (bal_page[g][1] == 0 || sleep_s < BAL_SLEEP_ACCEPT_S) {
      end_bal_cycle("sleep not accepted (BMS slept %lus, valid flag %lu)", (unsigned long)sleep_s,
                    (unsigned long)bal_page[g][1]);
      leave_bal_hold();
      return;
    }
    bal_sleep_checked = true;
  }

  if (bal_sweep_count == bal_hold_sweeps) {
    return;  // No new full 0x689 sweep
  }
  bal_hold_sweeps = bal_sweep_count;
  if (bal_last_nonzero == 0) {
    if (bal_hold_have_sum) {
      end_bal_cycle("done");
    } else {
      end_bal_cycle("no balancing planned (%s)", bal_no_plan_hint());
    }
    leave_bal_hold();
    return;
  }
  if (bal_hold_have_sum && bal_last_sum >= bal_hold_prev_sum) {
    if (bal_stall_sweeps < 0xFF) {
      bal_stall_sweeps++;
    }
    if (bal_stall_sweeps == BAL_PAUSE_SWEEPS) {
      logging.printf("[MG4] Balance cycle: balancing paused, likely %s\n", bal_inhibit_hint());
    }
  } else {
    bal_stall_sweeps = 0;
  }
  bal_hold_prev_sum = bal_last_sum;
  bal_hold_have_sum = true;
}

// Likely reason the BMS planned nothing after a valid sleep.
const char* Mg4Battery::bal_no_plan_hint() const {
  const uint8_t g = BAL_GATE_PAGE - 1;
  const uint16_t soc = bms_soc_centipercent;
  const bool top = datalayer.battery.status.cell_max_voltage_mV >= BAL_TOP_CELL_MV;
  if (soc > BAL_LOW_SOC_CP && soc < BAL_HIGH_SOC_CP && !top) {
    return "SoC in the flat mid range: charge above 80% first";
  }
  if (top && bal_page_seen[g] && bal_page[g][4] < BAL_TOP_REST_S) {
    return "rest under 30 min";
  }
  return is_lfp() ? "cell spread below the BMS threshold" : "the BMS's limits for NMC aren't known";
}

// Likely reason the BMS isn't running a planned balance. Below 12.4V the
// supply is only a cause if it dipped to 12.1V at some point, but nothing
// else restarts balancing until it is back at 12.4V. The BMS also pauses for
// a second (AFE?) temperature, which isn't visible here.
const char* Mg4Battery::bal_inhibit_hint() const {
  if (bms_12v_dV != 0 && bms_12v_dV <= BAL_12V_STOP_DV) {
    return "12V supply at or below 12.1V (restarts at 12.4V)";
  }
  if (bms_12v_dV != 0 && bms_12v_dV < BAL_12V_RESTART_DV) {
    return "12V supply under 12.4V after a dip (restarts at 12.4V)";
  }
  const int16_t dA = datalayer.battery.status.current_dA;
  if (dA > BAL_INHIBIT_CURRENT_DA || dA < -BAL_INHIBIT_CURRENT_DA) {
    return "pack current above 2A (restarts ~11s after it drops)";
  }
  if (bms_soc_centipercent <= BAL_INHIBIT_SOC_CP) {
    return "SoC at or below 10%";
  }
  if (datalayer.battery.status.temperature_max_dC >= 900) {
    return "cell temperature near 95C";
  }
  if (bms_12v_dV == 0) {
    return "unknown (12V supply not reported: at or below 12.1V?)";
  }
  return "unknown (AFE temperature?)";
}

// ---- Quick balance ----

bool Mg4Battery::is_lfp() {
  return datalayer.battery.info.chemistry == battery_chemistry_enum::LFP;
}

uint32_t Mg4Battery::qb_idle_needed_s() const {
  return qb_test.idle_s != 0 ? qb_test.idle_s : QB_REST_S;
}

uint32_t Mg4Battery::qb_interval_needed_s() const {
  if (qb_test.interval_s != 0) {
    return qb_test.interval_s;
  }
  const uint32_t h = user_selected_mg4_quick_balance_interval_h;
  return (h < 1 ? 1 : (h > 720 ? 720 : h)) * 3600;
}

// The BMS's own per-cell SoC spread in whole % (0xB0E5 page 1).
uint32_t Mg4Battery::bms_cell_soc_spread_pct() const {
  const uint32_t* w = bal_page[BAL_CELL_SOC_PAGE - 1];
  return bal_page_seen[BAL_CELL_SOC_PAGE - 1] && w[2] > w[3] ? w[2] - w[3] : 0;
}

// One start condition: whether it holds, and a line about it for the info
// page and the log.
bool Mg4Battery::qb_condition(uint8_t cond, unsigned long now_ms, char* text, size_t size) const {
  const auto& st = datalayer.battery.status;
  const unsigned max_mV = st.cell_max_voltage_mV;
  const unsigned min_mV = st.cell_min_voltage_mV;
  const bool cells_fresh = cell_voltage_freshness > 0;
  switch (cond) {
    case QB_READY: {
      const char* why = nullptr;
      if (!batteryIdentified) {
        why = "needs an identified pack";
      } else if (datalayer.system.status.system_status == FAULT || datalayer.system.info.equipment_stop_active) {
        why = "fault or equipment stop";
      } else if (datalayer.system.status.bms_reset_status != BMS_RESET_IDLE) {
        why = "BMS reset in progress";
      } else if (bal_cycle != BalCycle::OFF) {
        why = "a balance cycle is running";
      } else if (contactorState != ContactorState::CLOSED || !bms_driving()) {
        why = "contactors not closed in drive mode";
#ifdef MG4_AC_SNAP
      } else if (acsnap != AcSnap::ARMED && acsnap != AcSnap::DONE) {
        why = "SoC snap in progress";
#else
      } else if (socfix_state != SocFixState::WATCHING) {
        why = "SoC correction in progress";
#endif
      } else if (relearn_requested || relearn_state == Relearn::RUNNING) {
        why = "cell SoC re-learn in progress";
      } else if (clock_moved || clock_state == BmsClock::RUNNING) {
        why = "BMS clock still to be put back";
      } else if (clock_refused) {
        why = "the BMS refuses clock changes (restart to try again)";
      }
      snprintf(text, size, "%s", why ? why : "contactors closed in drive mode");
      return why == nullptr;
    }
    case QB_INTERVAL: {
      if (!qb_attempted) {
        snprintf(text, size, "no recent attempt");
        return true;
      }
      const unsigned long ago_s = (now_ms - qb_attempt_ms) / 1000;
      snprintf(text, size, "last attempt %lu min ago, next after %lu min", ago_s / 60,
               (unsigned long)qb_interval_needed_s() / 60);
      return ago_s >= qb_interval_needed_s();
    }
    case QB_TOP_CELL: {
      const unsigned from = is_lfp() ? QB_TOP_CELL_MV : QB_NMC_TOP_CELL_MV;
      const unsigned below = is_lfp() ? RELEARN_MAX_CELL_MV : MAX_CELL_VOLTAGE_NMC_MV;
      snprintf(text, size, "highest cell %u mV, needs %u-%u", max_mV, from, below - 1);
      return cells_fresh && max_mV >= from && max_mV < below;
    }
    case QB_LOW_CELL:
      if (!is_lfp()) {  // no flat part to stay clear of
        snprintf(text, size, "lowest cell %u mV (no lower limit on NMC)", min_mV);
        return cells_fresh;
      }
      snprintf(text, size, "lowest cell %u mV, needs %u or more", min_mV, (unsigned)RELEARN_PLATEAU_TOP_MV);
      return cells_fresh && min_mV >= RELEARN_PLATEAU_TOP_MV;
    case QB_SPREAD: {
      const int want = is_lfp() ? qb_low_cell_max_mV(max_mV) : (int)max_mV - QB_NMC_SPREAD_MV;
      snprintf(text, size, "lowest cell %u mV, needs %d or less for a %s SoC spread", min_mV, want,
               is_lfp() ? "1.5%" : "~1.8%");
      return cells_fresh && (int)min_mV <= want;
    }
    case QB_NO_PLAN: {
      bool left = bal_running;
      for (uint8_t i = 0; i < BAL_MAX_CELLS; i++) {
        left |= bal_demand[i] != 0 && bal_demand[i] != BAL_NOT_SEEN;
      }
      const bool known = bal_have_sum || qb_test.skip_sweep;
      snprintf(
          text, size, "%s",
          left ? "balancing already planned" : (known ? "no balancing planned" : "waiting for a full 0x689 sweep"));
      return known && !left;
    }
    case QB_SUPPLY:
      snprintf(text, size, "BMS 12V supply %u.%uV, needs 12.4V", (unsigned)(bms_12v_dV / 10),
               (unsigned)(bms_12v_dV % 10));
      return bms_12v_dV >= BAL_12V_RESTART_DV;
    case QB_TEMP:
      snprintf(text, size, "cells %d to %d C, needs %d-%d", st.temperature_min_dC / 10, st.temperature_max_dC / 10,
               (int)QB_MIN_TEMP_DC / 10, (int)QB_MAX_TEMP_DC / 10);
      return temp_freshness > 0 && st.temperature_min_dC >= QB_MIN_TEMP_DC && st.temperature_max_dC <= QB_MAX_TEMP_DC;
    case QB_PAGE1:
      if (!bal_page_seen[BAL_CELL_SOC_PAGE - 1]) {
        snprintf(text, size, "waiting for the BMS's cell SoCs (0xB0E5 page 1)");
        return false;
      }
      if (!is_lfp()) {
        snprintf(text, size, "BMS's own cell SoC spread %lu%%, needs %lu%% (no re-learn on NMC)",
                 (unsigned long)bms_cell_soc_spread_pct(), (unsigned long)BAL_TOP_SPREAD_PCT);
        return bms_cell_soc_spread_pct() >= BAL_TOP_SPREAD_PCT;
      }
      snprintf(text, size, "BMS's own cell SoC spread %lu%%%s", (unsigned long)bms_cell_soc_spread_pct(),
               bms_cell_soc_spread_pct() < QB_RELEARN_BELOW_PCT ? " (will re-learn first)" : "");
      return true;
    case QB_SETTLED: {
      const uint32_t want_s = qb_test.settle_s != 0 ? qb_test.settle_s : QB_SETTLE_S;
      const unsigned long s = qb_settle_mV != 0 ? (now_ms - qb_settle_ms) / 1000 : 0;
      snprintf(text, size, "highest cell steady within %u mV for %lu min, needs %lu", (unsigned)QB_SETTLE_MV, s / 60,
               (unsigned long)want_s / 60);
      return qb_settle_mV != 0 && s >= want_s;
    }
    case QB_REST: {
      const unsigned long s = qb_resting ? (now_ms - qb_rest_ms) / 1000 : 0;
      const int dA = st.current_dA;
      int n = snprintf(text, size, "closed and under %d A for %lu min, needs %lu (now %s%d.%d A, longest %lu min",
                       SHUTDOWN_IDLE_DA / 10, s / 60, (unsigned long)qb_idle_needed_s() / 60, dA < 0 ? "-" : "",
                       abs(dA) / 10, abs(dA) % 10, (unsigned long)qb_rest_best_s / 60);
      if (qb_rest_ended && n > 0 && (size_t)n < size) {
        if (qb_rest_end_why) {
          n += snprintf(text + n, size - n, ", last ended by %s", qb_rest_end_why);
        } else {
          n += snprintf(text + n, size - n, ", last ended by %s%d.%d A", qb_rest_end_dA < 0 ? "-" : "",
                        abs(qb_rest_end_dA) / 10, abs(qb_rest_end_dA) % 10);
        }
      }
      if (n > 0 && (size_t)n < size) {
        snprintf(text + n, size - n, ")");
      }
      return qb_resting && s >= qb_idle_needed_s();
    }
    default:
      text[0] = '\0';
      return false;
  }
}

// Every 10ms tick, so no reading over the limit is missed: how long the pack
// has rested with the contactors closed, and how long the top cell was steady.
// Stale readings end both.
void Mg4Battery::qb_track_rest(unsigned long now_ms) {
  const bool fresh = cell_voltage_freshness > 0;
  const bool rest = contactorState == ContactorState::CLOSED && bms_closed() && shutdown_current_idle();
  if (rest && !qb_resting) {
    qb_rest_ms = now_ms;
  } else if (!rest && qb_resting) {
    qb_rest_ended = true;
    qb_rest_end_why = !fresh ? "missing cell data" : (shutdown_current_idle() ? "the contactors" : nullptr);
    qb_rest_end_dA = datalayer.battery.status.current_dA;
  }
  qb_resting = rest;
  if (rest && (now_ms - qb_rest_ms) / 1000 > qb_rest_best_s) {
    qb_rest_best_s = (now_ms - qb_rest_ms) / 1000;
  }

  const uint16_t mV = datalayer.battery.status.cell_max_voltage_mV;
  if (!fresh) {
    qb_settle_mV = 0;
  } else if (qb_settle_mV == 0 || mV >= qb_settle_mV + QB_SETTLE_MV || mV + QB_SETTLE_MV <= qb_settle_mV) {
    qb_settle_mV = mV;
    qb_settle_ms = now_ms;
  }
}

void Mg4Battery::qb_set_step(QbStep step, unsigned long now_ms) {
  qb_step = step;
  qb_step_ms = now_ms;
}

void Mg4Battery::qb_start(unsigned long now_ms) {
  const uint32_t spread = bms_cell_soc_spread_pct();
  logging.printf("[MG4] Quick balance started (cells %u-%u mV, BMS's cell SoC spread %lu%%)\n",
                 (unsigned)datalayer.battery.status.cell_min_voltage_mV,
                 (unsigned)datalayer.battery.status.cell_max_voltage_mV, (unsigned long)spread);
  bal_cycle = BalCycle::QUICK;
  qb_result[0] = '\0';
  qb_attempted = true;
  qb_attempt_ms = now_ms;
  qb_open_ms = 0;
  qb_open_for_ms = 0;
  qb_relearned = false;
  qb_moved = false;
  qb_clock_reads = 0;
  qb_clock_disagreed = 0;
  qb_slept_s = 0;
  qb_logged = 0xFF;
  if (spread >= QB_RELEARN_BELOW_PCT || !is_lfp()) {
    qb_read_clock(now_ms);
    return;
  }
  qb_page1_counter = bal_page[BAL_CELL_SOC_PAGE - 1][1];
  relearn_requested = true;
  qb_set_step(QbStep::RELEARN, now_ms);
}

void Mg4Battery::qb_read_clock(unsigned long now_ms) {
  clock_state = BmsClock::IDLE;
  qb_clock_reads = 0;
  qb_clock_agreed = 0;
  qb_set_step(QbStep::READ_CLOCK, now_ms);
}

void Mg4Battery::qb_open(unsigned long now_ms) {
  bal_wake_armed = false;
  qb_release = false;
  qb_set_step(QbStep::OPENING, now_ms);
  begin_shutdown();
}

// In OPEN_HOLD, t ticks after the pack opened: moves the BMS clock, then sends
// 0x169 without its keep-awake bits for a moment. True once we may go silent.
bool Mg4Battery::qb_open_hold_done(uint32_t t) {
  if (qb_open_ms == 0) {
    qb_open_ms = last_tick_ms;
    clock_state = BmsClock::IDLE;
  }
  if (clock_state == BmsClock::IDLE) {
    clock_begin(ClockJob::MOVE);  // tried again next tick if another request is queued
  }
  if (clock_state == BmsClock::DONE) {
    qb_moved = true;
    if (!qb_release && t + QB_RELEASE_T >= SHUTDOWN_OPEN_HOLD_T) {
      qb_release = true;
      qb_release_tick = mg4_seq_tick;
    }
    return qb_release && mg4_seq_tick - qb_release_tick >= QB_RELEASE_T;
  }
  // Without the clock change the sleep would count as seconds: close again.
  if (clock_state == BmsClock::FAILED) {
    abort_shutdown(ContactorState::WAITING_FOR_PACK, "BMS clock not changed");
  } else if (last_tick_ms - qb_open_ms >= QB_CLOCK_TIMEOUT_MS) {
    abort_shutdown(ContactorState::WAITING_FOR_PACK, "BMS clock change timed out");
  }
  return false;
}

// After the wake: did the BMS take the sleep as a long one, and is it balancing?
void Mg4Battery::qb_check(unsigned long now_ms) {
  if (qb_open_for_ms == 0 && contactorState == ContactorState::CLOSED && bms_closed()) {
    qb_open_for_ms = now_ms - qb_open_ms;
    logging.printf("[MG4] Quick balance: contactors were open for %lu.%lus\n", qb_open_for_ms / 1000,
                   qb_open_for_ms % 1000 / 100);
  }
  if (datalayer.system.status.system_status == FAULT) {
    end_bal_cycle("cancelled by fault");
    return;
  }
  if (contactorState == ContactorState::OPENING) {
    end_bal_cycle("the contactors did not close again");
    return;
  }
  const uint32_t* gate = bal_page[BAL_GATE_PAGE - 1];
  const bool gate_seen = bal_page_seen[BAL_GATE_PAGE - 1];
  if (gate_seen) {
    qb_slept_s = gate[0];
  }
  if (gate_seen && (gate[1] == 0 || gate[0] < QB_SLEEP_ACCEPT_S)) {
    end_bal_cycle("sleep not accepted (BMS slept %lus, valid flag %lu)", (unsigned long)gate[0],
                  (unsigned long)gate[1]);
    return;
  }
  if (gate_seen && qb_open_for_ms != 0) {
    bool planned = bal_running;
    for (uint8_t i = 0; i < BAL_MAX_CELLS; i++) {
      planned |= bal_demand[i] != 0 && bal_demand[i] != BAL_NOT_SEEN;
    }
    if (planned) {
      end_bal_cycle("balancing %s, contactors were open for %lus", bal_running ? "running" : "planned",
                    (qb_open_for_ms + 500) / 1000);
      return;
    }
    if (bal_have_sum) {  // a full sweep since the wake, all zero
      end_bal_cycle("no balancing planned (%s)", bal_no_plan_hint());
      return;
    }
  }
  if (now_ms - qb_step_ms >= QB_CHECK_MAX_MS) {
    end_bal_cycle("no result from the BMS after %lu min", QB_CHECK_MAX_MS / 60000);
  }
}

// Every 10ms tick, after the contactor state machine.
void Mg4Battery::qb_tick(unsigned long now_ms) {
  qb_track_rest(now_ms);

  if (bal_cycle != BalCycle::QUICK) {
    if (now_ms - qb_last_eval_ms < 1000) {
      return;
    }
    qb_last_eval_ms = now_ms;
    if (qb_attempted && now_ms - qb_attempt_ms >= qb_interval_needed_s() * 1000UL) {
      qb_attempted = false;
    }
    if (!user_selected_mg4_quick_balance) {
      qb_logged = 0xFF;
      return;
    }
    char text[160];
    uint8_t blocking = 0;
    while (blocking < QB_COND_COUNT && qb_condition(blocking, now_ms, text, sizeof(text))) {
      blocking++;
    }
    if (blocking == QB_COND_COUNT) {
      qb_start(now_ms);
    } else if (blocking != qb_logged && (qb_logged == 0xFF || now_ms - qb_logged_ms >= QB_LOG_MIN_MS)) {
      logging.printf("[MG4] Quick balance waiting: %s\n", text);
      qb_logged = blocking;
      qb_logged_ms = now_ms;
    }
    return;
  }

  if (qb_step == QbStep::RELEARN || qb_step == QbStep::WAIT_SPREAD || qb_step == QbStep::READ_CLOCK ||
      qb_step == QbStep::TEST_CLOCK) {
    // Still closed: any change of circumstances calls it off.
    if (contactorState != ContactorState::CLOSED || !bms_closed()) {
      end_bal_cycle("stopped before opening: contactors opened");
      return;
    }
    if (!qb_resting) {
      end_bal_cycle("stopped before opening: pack no longer at rest");
      return;
    }
  }

  switch (qb_step) {
    case QbStep::IDLE:
      break;
    case QbStep::RELEARN:
      if (relearn_requested || relearn_state == Relearn::RUNNING) {
        if (now_ms - qb_step_ms >= QB_RELEARN_MAX_MS) {
          end_bal_cycle("stopped before opening: cell SoC re-learn timed out");
        }
      } else if (relearn_state == Relearn::DONE) {
        qb_relearned = true;
        qb_set_step(QbStep::WAIT_SPREAD, now_ms);
      } else {
        end_bal_cycle("stopped before opening: re-learn failed, %s", relearn_result);
      }
      break;
    case QbStep::WAIT_SPREAD: {
      const uint32_t spread = bms_cell_soc_spread_pct();
      const bool refreshed = bal_page[BAL_CELL_SOC_PAGE - 1][1] != qb_page1_counter;
      if (spread >= QB_RELEARN_BELOW_PCT || (refreshed && spread >= BAL_TOP_SPREAD_PCT)) {
        logging.printf("[MG4] Quick balance: BMS's cell SoC spread is now %lu%%\n", (unsigned long)spread);
        qb_read_clock(now_ms);
      } else if (now_ms - qb_step_ms >= QB_SPREAD_MAX_MS) {
        end_bal_cycle("stopped before opening: BMS's cell SoC spread still %lu%% after the re-learn",
                      (unsigned long)spread);
      }
      break;
    }
    case QbStep::READ_CLOCK:
      if (clock_state == BmsClock::DONE) {
        const int64_t elapsed_s = (int64_t)((clock_read_ms - clock_ref_ms) / 1000);
        const int64_t diff_s = clock_read_s - clock_ref_s - elapsed_s;
        const bool agree = qb_clock_reads > 0 && diff_s >= -QB_CLOCK_AGREE_S && diff_s <= QB_CLOCK_AGREE_S;
        clock_ref_s = clock_read_s;
        clock_ref_ms = clock_read_ms;
        clock_state = BmsClock::IDLE;
        if (qb_clock_reads > 0 && !agree) {
          qb_clock_disagreed++;
        }
        qb_clock_reads++;
        qb_clock_agreed = agree ? qb_clock_agreed + 1 : 1;
        if (qb_clock_agreed >= QB_CLOCK_AGREEING) {
          qb_set_step(QbStep::TEST_CLOCK, now_ms);
          break;
        }
      }
      if (clock_state == BmsClock::FAILED) {
        end_bal_cycle("stopped before opening: BMS clock: %s", clock_result);
      } else if (qb_clock_reads >= QB_CLOCK_READS_MAX || now_ms - qb_step_ms >= QB_CLOCK_READ_MAX_MS) {
        end_bal_cycle("stopped before opening: BMS clock not steady");
      } else if (clock_state == BmsClock::IDLE &&
                 (qb_clock_reads == 0 || now_ms - clock_ref_ms >= QB_CLOCK_READ_GAP_MS)) {
        clock_begin(ClockJob::READ);
      }
      break;
    case QbStep::TEST_CLOCK:
      if (clock_state == BmsClock::DONE) {
        qb_open(now_ms);
      } else if (clock_state == BmsClock::FAILED) {
        end_bal_cycle("stopped before opening: BMS clock: %s", clock_result);
      } else if (now_ms - qb_step_ms >= QB_CLOCK_TEST_MAX_MS) {
        end_bal_cycle("stopped before opening: BMS clock test timed out");
      } else if (clock_state == BmsClock::IDLE) {
        clock_begin(ClockJob::TEST);  // tried again next tick if another request is queued
      }
      break;
    case QbStep::OPENING:
      if (contactorState == ContactorState::SLEEPING) {
        qb_release = false;
        qb_set_step(QbStep::ASLEEP, now_ms);
      }
      break;
    case QbStep::ASLEEP:
      if (contactorState != ContactorState::SLEEPING && contactorState != ContactorState::WAKING) {
        qb_set_step(QbStep::CHECK, now_ms);
      }
      break;
    case QbStep::CHECK:
      qb_check(now_ms);
      break;
  }
}

static void append_hm(String& html, unsigned long minutes) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%luh%02lum", minutes / 60, minutes % 60);
  html += buf;
}

void Mg4Battery::render_quick_balance_html(String& html) {
  char text[160];
  html += "<h3>Quick balance</h3>";
  if (qb_result[0]) {
    html += "Last run, ";
    append_hm(html, (last_tick_ms - qb_end_ms) / 60000);
    html += " ago: ";
    html += qb_result;
    html += "<br>";
    if (qb_relearned || qb_clock_reads > 0) {
      html += "Details: ";
      html += qb_relearned ? "re-learn done, " : "no re-learn, ";
      snprintf(text, sizeof(text), "%u clock reads (%u disagreed)", (unsigned)qb_clock_reads,
               (unsigned)qb_clock_disagreed);
      html += text;
      if (qb_moved) {
        snprintf(text, sizeof(text), ", clock +%d min", (int)(QB_CLOCK_STEP_S / 60));
        html += text;
      }
      if (qb_slept_s > 0) {
        snprintf(text, sizeof(text), ", BMS counted %lus of sleep", (unsigned long)qb_slept_s);
        html += text;
      }
      html += "<br>";
    }
  }
  if (clock_result[0]) {
    html += "BMS clock: ";
    html += clock_result;
    html += "<br>";
  }
  if (bal_cycle == BalCycle::QUICK) {
    html += "Running: ";
    switch (qb_step) {
      case QbStep::RELEARN:
        html += "re-learning the cell SoCs";
        break;
      case QbStep::WAIT_SPREAD:
        html += "waiting for the BMS to show the cell SoC spread";
        break;
      case QbStep::READ_CLOCK:
        snprintf(text, sizeof(text), "reading the BMS clock (%u so far, last %u of %u needed agree)",
                 (unsigned)qb_clock_reads, (unsigned)qb_clock_agreed, (unsigned)QB_CLOCK_AGREEING);
        html += text;
        break;
      case QbStep::TEST_CLOCK:
        html += "checking that the BMS clock can be set";
        break;
      case QbStep::OPENING:
        html += "opening the contactors";
        break;
      case QbStep::ASLEEP:
        html += "short sleep";
        break;
      case QbStep::CHECK:
        html += "checking that the BMS balances";
        break;
      default:
        break;
    }
    snprintf(text, sizeof(text), ", for %lus (%lus since the start", (last_tick_ms - qb_step_ms) / 1000,
             (last_tick_ms - qb_attempt_ms) / 1000);
    html += text;
    if (qb_open_ms != 0) {
      snprintf(text, sizeof(text), ", contactors %s %lus", qb_open_for_ms != 0 ? "were open for" : "open for",
               (qb_open_for_ms != 0 ? qb_open_for_ms : last_tick_ms - qb_open_ms) / 1000);
      html += text;
    }
    html += ")<br>";
    return;
  }
  // Also shown while off, to see on a real pack whether and when it would start.
  html += user_selected_mg4_quick_balance ? "On, starts when all of these hold:<br>"
                                          : "Off (see Settings), would start when all of these hold:<br>";
  for (uint8_t i = 0; i < QB_COND_COUNT; i++) {
    html += qb_condition(i, last_tick_ms, text, sizeof(text)) ? "&#10003; " : "&#10007; ";
    html += text;
    html += "<br>";
  }
}

// ---- BMS clock (DID 0xB06D) ----

// Seconds since 2000-01-01, or false if the bytes are no valid date.
bool Mg4Battery::bms_clock_decode(const uint8_t* b, int64_t* seconds) {
  static const uint8_t DAYS[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const unsigned y = b[0], mo = b[1], d = b[2];
  if (y > 99 || mo < 1 || mo > 12 || d < 1 || b[3] > 23 || b[4] > 59 || b[5] > 59 ||
      d > DAYS[mo - 1] + (mo == 2 && y % 4 == 0 ? 1u : 0u)) {
    return false;
  }
  int64_t days = y * 365 + (y + 3) / 4 + d - 1;  // 2000 and every 4th year to 2099 are leap years
  for (unsigned m = 1; m < mo; m++) {
    days += DAYS[m - 1] + (m == 2 && y % 4 == 0 ? 1 : 0);
  }
  *seconds = days * 86400 + b[3] * 3600 + b[4] * 60 + b[5];
  return true;
}

void Mg4Battery::bms_clock_encode(int64_t seconds, uint8_t* b) {
  static const uint8_t DAYS[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  uint32_t days = (uint32_t)(seconds / 86400);
  const uint32_t s = (uint32_t)(seconds % 86400);
  uint32_t y = 0;
  while (days >= (y % 4 == 0 ? 366u : 365u)) {
    days -= y % 4 == 0 ? 366 : 365;
    y++;
  }
  uint32_t m = 0;
  while (days >= DAYS[m] + (m == 1 && y % 4 == 0 ? 1u : 0u)) {
    days -= DAYS[m] + (m == 1 && y % 4 == 0 ? 1 : 0);
    m++;
  }
  b[0] = y;
  b[1] = m + 1;
  b[2] = days + 1;
  b[3] = s / 3600;
  b[4] = s / 60 % 60;
  b[5] = s % 60;
}

// Starts a sequence that reads the clock, sets it to the reference (so nothing
// changes), moves it QB_CLOCK_STEP_S ahead of that, or puts it back. False if another UDS request is queued.
bool Mg4Battery::clock_begin(ClockJob job) {
  if (!start_sequence(CLOCK_START)) {
    return false;
  }
  clock_job = job;
  clock_state = BmsClock::RUNNING;
  return true;
}

void Mg4Battery::clock_finish(bool ok, const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  vsnprintf(clock_result, sizeof(clock_result), fmt, args);
  va_end(args);
  clock_state = ok ? BmsClock::DONE : BmsClock::FAILED;
  logging.printf("[MG4] BMS clock: %s\n", clock_result);
}

void Mg4Battery::clock_sequence_step(uint16_t state, uint8_t sid, const uint8_t* data, uint16_t len) {
  static const uint8_t EXTENDED_SESSION[] = {0x03};
  static const uint8_t DID[] = {CLOCK_DID >> 8, CLOCK_DID & 0xFF};
  const uint8_t nrc = (sid == 0x7F && len >= 3) ? data[2] : 0;
  // What the clock would read by now if it had not been moved.
  const int64_t right_s = clock_ref_s + (int64_t)((last_tick_ms - clock_ref_ms) / 1000);
  int64_t target_s = 0;
  switch (state) {
    case CLOCK_START:
      if (!send_sequence_message(CLOCK_SESSION, SID::DiagnosticSessionControl, EXTENDED_SESSION,
                                 sizeof(EXTENDED_SESSION), CLOCK_TIMEOUT, 1)) {
        clock_finish(false, "could not send the session request");
      }
      return;
    case CLOCK_SESSION:
      if (sid != 0x50) {
        clock_finish(false, "extended session refused (NRC %02X)", nrc);
        return;
      }
      if (clock_job == ClockJob::READ || clock_job == ClockJob::RESTORE) {
        if (!send_sequence_message(CLOCK_READ, SID::ReadDataByIdentifier, DID, sizeof(DID), CLOCK_TIMEOUT, 1)) {
          clock_finish(false, "could not send the read");
        }
        return;
      }
      if (bal_cycle != BalCycle::QUICK ||
          qb_step != (clock_job == ClockJob::TEST ? QbStep::TEST_CLOCK : QbStep::OPENING)) {
        clock_finish(false, "not changed, cycle cancelled");
        return;
      }
      target_s = clock_job == ClockJob::TEST ? right_s : right_s + QB_CLOCK_STEP_S;
      break;  // to the write
    case CLOCK_READ: {
      if (sid != 0x62 || len < 9) {
        clock_finish(false, "read refused (NRC %02X)", nrc);
        return;
      }
      clock_read_ms = last_tick_ms;
      if (!bms_clock_decode(data + 3, &clock_read_s)) {
        // Perhaps a momentary all zeros. As a plain read it counts as one that
        // agrees with nothing, not even another like it.
        clock_read_s = -1;
        clock_finish(clock_job == ClockJob::READ, "not a valid date");
        return;
      }
      if (clock_job == ClockJob::READ) {
        clock_finish(true, "read 20%02u-%02u-%02u %02u:%02u:%02u", data[3], data[4], data[5], data[6], data[7],
                     data[8]);
        return;
      }
      // Only undo a change that is really there. Anything else may be one of
      // the momentary wrong dates, so it is read again later.
      const int64_t off_s = clock_read_s - right_s;
      if (off_s >= -CLOCK_TOLERANCE_S && off_s <= CLOCK_TOLERANCE_S) {
        clock_moved = false;
        clock_finish(true, "already right");
        return;
      }
      if (off_s < QB_CLOCK_STEP_S - CLOCK_TOLERANCE_S || off_s > QB_CLOCK_STEP_S + CLOCK_TOLERANCE_S) {
        clock_finish(false, "off by %ld s, not our change: left alone", (long)off_s);
        return;
      }
      target_s = clock_read_s - QB_CLOCK_STEP_S;
      break;  // to the write
    }
    case CLOCK_WRITE:
      if (sid == 0x6E) {
        clock_moved = clock_job == ClockJob::MOVE;
        if (clock_moved) {
          clock_finish(true, "moved forward %d min", (int)(QB_CLOCK_STEP_S / 60));
        } else {
          clock_finish(true, clock_job == ClockJob::TEST ? "can be set" : "put back");
        }
      } else {
        if (clock_job != ClockJob::RESTORE) {
          clock_moved = false;
          clock_refused = nrc != 0x21 && nrc != 0x22;  // busy or wrong conditions may pass
        }
        clock_finish(false, "write refused (NRC %02X)", nrc);
      }
      return;
    default:
      return;
  }

  uint8_t write[8] = {DID[0], DID[1]};
  bms_clock_encode(target_s, write + 2);
  if (!send_sequence_message(CLOCK_WRITE, SID::WriteDataByIdentifier, write, sizeof(write), CLOCK_WRITE_TIMEOUT, 1)) {
    clock_finish(false, "could not send the write");
    return;
  }
  if (clock_job == ClockJob::MOVE) {
    clock_moved = true;  // assumed until the BMS says otherwise
    clock_tries = 0;
  }
}

// Puts the clock back once the BMS is awake and the quick balance is over,
// however it ended.
void Mg4Battery::clock_restore_tick(unsigned long now_ms) {
  if (!clock_moved || clock_state == BmsClock::RUNNING || bal_cycle == BalCycle::QUICK ||
      relearn_state == Relearn::RUNNING || cell_voltage_freshness <= 0) {
    return;
  }
  if (contactorState != ContactorState::CLOSED && contactorState != ContactorState::OPENING &&
      contactorState != ContactorState::BAL_HOLD) {
    return;
  }
  if (clock_tries > 0 && now_ms - clock_try_ms < CLOCK_RESTORE_RETRY_MS) {
    return;
  }
  if (clock_tries >= CLOCK_RESTORE_TRIES) {
    clock_moved = false;
    snprintf(clock_result, sizeof(clock_result), "could not be put back, may be %d min fast",
             (int)(QB_CLOCK_STEP_S / 60));
    logging.printf("[MG4] BMS clock: %s\n", clock_result);
    return;
  }
  if (clock_begin(ClockJob::RESTORE)) {
    clock_tries++;
    clock_try_ms = now_ms;
  }
}

void Mg4Battery::transmit_can(unsigned long currentMillis) {
  if (datalayer.system.status.bms_reset_status != BMS_RESET_IDLE) {
    // Transmitting towards battery is halted while BMS is being reset
    previousMillis10 = currentMillis;
    return;
  }

  if (currentMillis - previousMillis10 >= INTERVAL_10_MS) {
    previousMillis10 = currentMillis;

    last_tick_ms = currentMillis;
    contactor_state_tick(currentMillis);
    const bool sleeping = contactorState == ContactorState::SLEEPING;
    if (sleeping) {
      sleep_tick(currentMillis);
    }
    qb_tick(currentMillis);
    clock_restore_tick(currentMillis);

    // We don't send any contactor messages until we've decided whether we're
    // opening or closing (to allow a closed pack to stay closed during reboot),
    // or at all while sleeping.
    if (contactorState != ContactorState::WAITING_FOR_PACK && !sleeping) {
      update_047_08a();
      transmit_can_frame(&MG4_047_FD);
      transmit_can_frame(&MG4_08A_FD);
      bool send_169 = DRIVE_MODE_FRAMES;
#ifdef MG4_AC_SNAP
      send_169 = send_169 && !acsnap_ac_frames();
#endif
      if (send_169 && (mg4_seq_tick & 1) == 0) {
        update_169();
        transmit_can_frame(&MG4_169_FD);
      }

      // Free-running: advance the shared 10ms tick. Counters derive from its
      // absolute value, sequence signals from (tick - mg4_seq_start). No
      // wrapping, no per-state loops; CLOSING signals saturate and
      // CLOSED/OPENING hold steady levels (see update_047_08a).
      ++mg4_seq_tick;
    }

    if (currentMillis - previousMillis100 >= INTERVAL_100_MS) {
      previousMillis100 = currentMillis;

      if (!sleeping) {
        // 0x4F3 (FD) NM frame with the active wake-up bit set.
        transmit_can_frame(&MG4_4F3_FD);
      }

      if (contactorState != ContactorState::WAITING_FOR_PACK && !sleeping) {
        // Called after the fast tick increment, so the slow derivation
        // (tick - start)/10 matches the legacy (index+1)/10 exactly.
        update_313_314();
        transmit_can_frame(&MG4_313_FD);
        transmit_can_frame(&MG4_314_FD);
      }
    }
  }

  relearn_tick(currentMillis);
  if (contactorState != ContactorState::SLEEPING) {
    // UDS polling pauses while sleeping; anything in
    // flight just times out once it resumes.
    transmit_uds_can(currentMillis);
  }
}

uint16_t Mg4Battery::handle_pid(uint16_t pid, uint32_t value, const uint8_t* data, uint16_t length) {
  // Called by the UDS superclass for every successful PID response. `value` is
  // the big-endian PID value (up to 4 bytes), `data` points at the raw value
  // bytes (without the SID/DID header). Return 0 to continue the scan list.
  switch (pid) {
    case POLL_BATTERY_SOH:
      datalayer.battery.status.soh_pptt = value;
      break;
    case POLL_BALANCING_STATUS:
      record_bal_status(data, length);
      break;
    // case POLL_MIN_CELL_TEMPERATURE:
    //   datalayer.battery.status.temperature_min_dC = ((int32_t)value - 20000) / 50;
    //   temp_freshness = 10;
    //   break;
    // case POLL_MAX_CELL_TEMPERATURE:
    //   datalayer.battery.status.temperature_max_dC = ((int32_t)value - 20000) / 50;
    //   temp_freshness = 10;
    //   break;
    case POLL_ECU_HARDWARE_NUMBER:
      memcpy(pid_ecu_hw_number, data, length > sizeof(pid_ecu_hw_number) ? sizeof(pid_ecu_hw_number) : length);
      if (!batteryIdentified)
        identify_battery();
      break;
    case POLL_VIN:
      memcpy(pid_vin, data, length > sizeof(pid_vin) ? sizeof(pid_vin) : length);
      break;
    case POLL_ECU_SOFTWARE_NUMBER:
      memcpy(pid_ecu_sw_number, data, length > sizeof(pid_ecu_sw_number) ? sizeof(pid_ecu_sw_number) : length);
      break;  // End of cycle
  }

  return 0;  // Continue normal PID cycling
}

void Mg4Battery::identify_battery() {
  if (pid_ecu_hw_number[8] == 0 || pid_ecu_hw_number[9] == 0) {
    // No valid ECU hardware number received yet
    return;
  }

  auto setup_battery = [&](battery_chemistry_enum chem, uint32_t cap, uint8_t num_cells) {
    datalayer.battery.info.chemistry = chem;
    datalayer.battery.info.number_of_cells = num_cells;
    datalayer.battery.info.total_capacity_Wh = cap;

    if (chem == LFP) {
      datalayer.battery.info.max_cell_voltage_mV = MAX_CELL_VOLTAGE_LFP_MV;
      datalayer.battery.info.min_cell_voltage_mV = MIN_CELL_VOLTAGE_LFP_MV;
    } else {
      datalayer.battery.info.max_cell_voltage_mV = MAX_CELL_VOLTAGE_NMC_MV;
      datalayer.battery.info.min_cell_voltage_mV = MIN_CELL_VOLTAGE_NMC_MV;
    }

    working_cell_max_mV = datalayer.battery.info.max_cell_voltage_mV -
                          ((chem == LFP) ? WORKING_MAX_MARGIN_LFP_MV : WORKING_MAX_MARGIN_MV);
    working_cell_min_mV = datalayer.battery.info.min_cell_voltage_mV + WORKING_MIN_MARGIN_MV;
    datalayer.battery.info.max_cell_voltage_deviation_mV =
        (chem == LFP) ? MAX_CELL_DEVIATION_LFP_MV : MAX_CELL_DEVIATION_NMC_MV;

    datalayer.battery.info.max_design_voltage_dV =
        (datalayer.battery.info.max_cell_voltage_mV * (uint32_t)datalayer.battery.info.number_of_cells) / 100;
    datalayer.battery.info.min_design_voltage_dV =
        (datalayer.battery.info.min_cell_voltage_mV * (uint32_t)datalayer.battery.info.number_of_cells) / 100;

    logging.printf("[MG4] Detected %ds %dWh %s battery\n", datalayer.battery.info.number_of_cells,
                   datalayer.battery.info.total_capacity_Wh, chem == LFP ? "LFP" : "NMC");

    batteryIdentified = true;
  };

  // MG HS gen2 (120s LFP, 24.7kWh). It doesn't broadcast the 0x554 NTSC
  // serial, so there's no chemistry letter to check; match the one known
  // ECU hardware number exactly instead.
  static const char MG_HS2_HW_NUMBER[] = "33X2240429";
  if (memcmp(pid_ecu_hw_number, MG_HS2_HW_NUMBER, sizeof(pid_ecu_hw_number)) == 0) {
    setup_battery(LFP, 24700, 120);
    return;
  }

  if (ntsc_serial[4] == 0) {
    // No valid NTSC serial chemistry received yet
    return;
  }

  battery_chemistry_enum chemistry;
  if (ntsc_serial[4] == 'B') {
    chemistry = LFP;
  } else {
    chemistry = NMC;
  }

  uint8_t capacity = ((pid_ecu_hw_number[8] - '0') * 10) + (pid_ecu_hw_number[9] - '0');

  if (capacity == 49 && chemistry == LFP) {
    setup_battery(chemistry, 49000, 100);
  } else if (capacity == 51 && chemistry == LFP) {
    setup_battery(chemistry, 51000, 104);
  } else if (capacity == 64 && chemistry == NMC) {
    setup_battery(chemistry, 64000, 104);
  } else if (capacity == 77 && chemistry == NMC) {
    setup_battery(chemistry, 77000, 108);
  } else {
    logging.printf("[MG4] Unknown battery: %d %c\n", capacity, ntsc_serial[4]);
  }
}

void Mg4Battery::setup(void) {  // Performs one time setup at startup
  setup_uds(0x7E5, 0, {.fd = true, .security_access_level = 1});

  // Isolation resistance comes from the 0x30B broadcast, not PID 0xB045.
  static const uint16_t POLL_LIST[] = {POLL_BATTERY_SOH, POLL_BALANCING_STATUS,
                                       // POLL_MIN_CELL_TEMPERATURE,
                                       // POLL_MAX_CELL_TEMPERATURE,
                                       POLL_ECU_HARDWARE_NUMBER, POLL_VIN, POLL_ECU_SOFTWARE_NUMBER};

  set_pid_scan_list(POLL_LIST, sizeof(POLL_LIST) / sizeof(POLL_LIST[0]));
  dtc = &datalayer.battery.dtc;

  bal_reset();

  strncpy(datalayer.system.info.battery_protocol, Name, 63);
  datalayer.system.info.battery_protocol[63] = '\0';
  datalayer.system.status.battery_allows_contactor_closing = true;
  // Sync the manual open/close edge detector so a persisted equipment stop
  // is not mistaken for a fresh manual action on the first tick.
  last_equipment_stop = datalayer.system.info.equipment_stop_active;

  //
  datalayer.battery.info.chemistry = NMC;
  datalayer.battery.info.number_of_cells = 108;
  datalayer.battery.info.max_cell_voltage_deviation_mV = MAX_CELL_DEVIATION_LFP_MV;

  // Start with wide voltage limits until we identify pack
  datalayer.battery.info.max_cell_voltage_mV = MAX_CELL_VOLTAGE_NMC_MV;
  datalayer.battery.info.min_cell_voltage_mV = MIN_CELL_VOLTAGE_LFP_MV;
  working_cell_max_mV = datalayer.battery.info.max_cell_voltage_mV - WORKING_MAX_MARGIN_MV;
  working_cell_min_mV = datalayer.battery.info.min_cell_voltage_mV + WORKING_MIN_MARGIN_MV;

  datalayer.battery.info.max_design_voltage_dV =
      (datalayer.battery.info.number_of_cells * datalayer.battery.info.max_cell_voltage_mV) / 100;
  datalayer.battery.info.min_design_voltage_dV =
      (datalayer.battery.info.number_of_cells * datalayer.battery.info.min_cell_voltage_mV) / 100;
}

// Renders characters if printable, otherwise as [xx] hex. Truncates rather
// than overflowing buf_size.
static void print_chars_or_hex(char* buf, uint16_t buf_size, const uint8_t* data, uint16_t length) {
  int ptr = 0;
  for (int i = 0; i < length && ptr < buf_size - 5; i++) {
    if (data[i] >= 32 && data[i] <= 126) {
      buf[ptr++] = (char)data[i];
    } else {
      int written = sprintf(buf + ptr, "[%02x]", data[i]);
      ptr += written;
    }
  }
  buf[ptr] = '\0';
}

String Mg4Battery::get_uds_info_html() {
  // Reserve enough up front that the appends below never reallocate: ~1KB of
  // fixed text, up to 9 chars per isolation history sample (8-digit ohms +
  // comma) and the balancing listing.
  String html;
#ifdef MG4_AC_SNAP
  const uint32_t soc_budget = ACSNAP_HTML_BUDGET;
#else
  const uint32_t soc_budget = SOCFIX_HTML_BUDGET;
#endif
  html.reserve(1024 + SUMMARY_HTML_BUDGET + SLEEP_HTML_BUDGET + MODE_HTML_BUDGET + iso_history_count * 9 +
               BAL_HTML_BUDGET + BAL_STATUS_HTML_BUDGET + soc_budget + RELEARN_HTML_BUDGET + QUICK_BALANCE_HTML_BUDGET);

  render_summary_html(html);
  render_sleep_html(html);

  html += "<h3>Pack details</h3>";
  if (SNAP_IN_DRIVE) {
    html += "Snap attempt active: ";
    html += snapEnded ? "NO" : "YES";
  } else {
#ifdef MG4_AC_SNAP
    render_acsnap_html(html);
#else
    render_socfix_html(html);
#endif
  }
  html += "<br>Isolation resistance: ";
  if (!iso_bcast_received) {
    html += "N/A";
  } else if (!iso_bcast_valid) {
    html += "invalid";
  } else {
    html += String((uint32_t)iso_bcast_raw * ISO_OHMS_PER_COUNT);
    html += " ohms";
  }
  if (iso_history_count > 0) {
    // Oldest sample first, comma separated, so the series can be pasted into a
    // spreadsheet and plotted.
    html += "<br>Isolation history (ohms): ";
    for (uint16_t i = 0; i < iso_history_count; i++) {
      uint16_t idx = (iso_history_head + ISO_HISTORY_SAMPLES - iso_history_count + i) % ISO_HISTORY_SAMPLES;
      if (i > 0) {
        html += ",";
      }
      html += String((uint32_t)iso_history[idx] * ISO_OHMS_PER_COUNT);
    }
  }
  char buf[96];
  if (bms_limit_freshness > 0) {
    // Limits are whole multiples of 0.5kW, so one decimal place is exact.
    snprintf(buf, sizeof(buf), "<br>BMS limits: charge %lu.%lu kW, discharge %lu.%lu kW",
             (unsigned long)(bms_max_charge_W / 1000), (unsigned long)(bms_max_charge_W % 1000 / 100),
             (unsigned long)(bms_max_discharge_W / 1000), (unsigned long)(bms_max_discharge_W % 1000 / 100));
    html += buf;
  } else {
    html += "<br>BMS limits: N/A";
  }

  render_quick_balance_html(html);
  render_bal_status_html(html);
  render_balancing_html(html);

  return html;
}

void Mg4Battery::render_summary_html(String& html) {
  char buf[96];
  // Identifiers read as all zeros until the BMS has answered.
  auto append_id = [&](const uint8_t* data, uint16_t length) {
    if (data[0] == 0) {
      html += "N/A";
      return;
    }
    print_chars_or_hex(buf, sizeof(buf), data, length);
    html += buf;
  };
  auto append_iso_min = [&](uint16_t raw) {
    if (raw == ISO_NONE) {
      html += "N/A";
      return;
    }
    html += String((uint32_t)raw * ISO_OHMS_PER_COUNT);
    html += " ohms";
  };
  html += "<h3>Summary</h3>";
  // Pack-reported precharge/contactor state (0x15B byte[21]&0xF)
  html += "Contactor state: ";
  html += pack_contactors.label();
  if (pack_contactors.received) {
    html += " (";
    html += pack_contactors.state;
    html += ")";
  }
  html += "<br>";
  render_mode_html(html);
  html += "<br>BMS hardware version: ";
  append_id(pid_ecu_hw_number, sizeof(pid_ecu_hw_number));
  html += "<br>BMS software version: ";
  append_id(pid_ecu_sw_number, sizeof(pid_ecu_sw_number));
  html += "<br>Traceability code: ";
  html += ntsc_serial[0] ? ntsc_serial : "N/A";
  html += "<br>VIN: ";
  append_id(pid_vin, sizeof(pid_vin));
  html += "<br>";
  render_sleep_rest_html(html);
  render_cell_soc_spread_html(html);
  render_relearn_html(html);
  html += "Lowest isolation resistance, contactors open: ";
  append_iso_min(iso_min_open_raw);
  html += "<br>Lowest isolation resistance, contactors closed: ";
  append_iso_min(iso_min_closed_raw);
}

// Mark every cell not-seen, so the next complete sweep is clearly fresh, and
// forget the 0xB0E5 pages (the sleep time belongs to the previous wake).
void Mg4Battery::bal_reset() {
  memset(bal_demand, 0xFF, sizeof(bal_demand));  // BAL_NOT_SEEN
  bal_last_cell = 0;
  bal_have_sum = false;
  memset(bal_page_seen, 0, sizeof(bal_page_seen));
  bal_flag_seen = false;
  bal_running = false;
  bms_12v_dV = 0;
}

// Log one summary line per complete sweep (every cell seen since the last
// reset). The total remaining minutes is the single number to compare before
// and after a sleep, and the balance cycle follows it.
void Mg4Battery::bal_sweep_complete() {
  uint8_t cells = datalayer.battery.info.number_of_cells;
  if (cells == 0 || cells > BAL_MAX_CELLS) {
    return;
  }
  uint16_t nonzero = 0;
  uint16_t max_min = 0;
  uint32_t sum = 0;
  for (uint8_t i = 0; i < cells; i++) {
    if (bal_demand[i] == BAL_NOT_SEEN) {
      return;
    }
    if (bal_demand[i] != 0) {
      nonzero++;
      sum += bal_demand[i];
      if (bal_demand[i] > max_min) {
        max_min = bal_demand[i];
      }
    }
  }
  bal_last_sum = sum;
  bal_last_nonzero = nonzero;
  bal_last_max = max_min;
  bal_have_sum = true;
  bal_sweep_count++;
  logging.printf("[MG4] Balancing sweep: %u/%u cells balancing, %lu min remaining in total\n", (unsigned)nonzero,
                 (unsigned)cells, (unsigned long)sum);
}

void Mg4Battery::render_sleep_html(String& html) {
  char buf[96];
  html += "<h3>Power state</h3>";
  switch (contactorState) {
    case ContactorState::SHUTTING_DOWN:
      if (shutdown_phase == ShutdownPhase::HOLD) {
        const int16_t dA = datalayer.battery.status.current_dA;
        const unsigned abs_dA = (unsigned)(dA < 0 ? -dA : dA);
        snprintf(buf, sizeof(buf), "Shutting down: waiting for zero current (%s%u.%u A)", dA < 0 ? "-" : "",
                 abs_dA / 10, abs_dA % 10);
        html += buf;
      } else if (shutdown_phase == ShutdownPhase::REQUEST_OPEN) {
        html += "Shutting down: waiting for the pack to open";
      } else {
        html += "Shutting down: pack open, going silent";
      }
      break;
    case ContactorState::SLEEPING: {
      const unsigned long s = (last_tick_ms - sleep_start_ms) / 1000;
      snprintf(buf, sizeof(buf), "Sleeping for %lu:%02lu:%02lu, ", s / 3600, (s / 60) % 60, s % 60);
      html += buf;
      if (sleep_ever_silent) {
        snprintf(buf, sizeof(buf), "BMS went silent %lu.%lus after sleep began, %u self-wakes%s",
                 sleep_silent_after_ms / 1000, (sleep_silent_after_ms % 1000) / 100, (unsigned)sleep_self_wakes,
                 sleep_bms_silent ? "" : " (transmitting now)");
        html += buf;
      } else {
        html += "BMS still transmitting";
      }
      break;
    }
    case ContactorState::WAKING:
      html += "Waking: waiting for the BMS";
      break;
    default:
      html += "Awake";
      break;
  }
  html += " (pack contactors: ";
  html += pack_contactors.label();
  html += ")";
  if (sleep_abort_reason) {
    html += "<br>Last sleep attempt aborted: ";
    html += sleep_abort_reason;
  }
  render_bal_cycle_html(html);
}

void Mg4Battery::render_bal_cycle_html(String& html) {
  char buf[48];
  if (bal_cycle == BalCycle::OFF || bal_cycle == BalCycle::QUICK) {
    if (bal_cycle_result[0]) {
      html += "<br>Last balance cycle: ";
      html += bal_cycle_result;
    }
    return;
  }
  html += "<br>Balance cycle: ";
  switch (contactorState) {
    case ContactorState::SHUTTING_DOWN:
      html += "shutting down (pack opening)";
      break;
    case ContactorState::SLEEPING:
      if (bal_wake_armed) {
        const unsigned long left = (long)(bal_wake_at_ms - last_tick_ms) > 0 ? bal_wake_at_ms - last_tick_ms : 0;
        snprintf(buf, sizeof(buf), "sleeping, waking in %lum%02lus", left / 60000, left / 1000 % 60);
        html += buf;
      } else {
        html += "waiting for the BMS to go silent";
      }
      if (sleep_self_wakes > 0) {
        snprintf(buf, sizeof(buf), " (%u self-wakes)", (unsigned)sleep_self_wakes);
        html += buf;
      }
      break;
    case ContactorState::WAKING:
      html += "waking";
      break;
    case ContactorState::BAL_HOLD:
      if (!bal_sleep_checked) {
        html += "awake, waiting for 0xB0E5 page 6";
      } else if (!bal_hold_have_sum) {
        html += "sleep accepted, waiting for a full 0x689 sweep";
      } else if (bal_flag_seen && !bal_running) {
        html += "balancing paused (0x309 flag clear). Likely: ";
        html += bal_inhibit_hint();
      } else if (bal_stall_sweeps >= BAL_PAUSE_SWEEPS) {
        html += "balancing paused: remaining time not falling. Likely: ";
        html += bal_inhibit_hint();
      } else {
        snprintf(buf, sizeof(buf), "balancing: %u cells, longest ", (unsigned)bal_last_nonzero);
        html += buf;
        append_hm(html, bal_last_max);
      }
      html += ", ";
      append_hm(html, (last_tick_ms - bal_hold_start_ms) / 60000);
      html += " into hold";
      break;
    default:
      break;
  }
}

void Mg4Battery::render_mode_html(String& html) {
  char buf[48];
  html += "Drive/charge mode: ";
  html += bms_mode_label();
  if (bms_pn_received) {
    snprintf(buf, sizeof(buf), " (PN %02X)", bms_pn);
    html += buf;
  }
}

void Mg4Battery::render_balancing_html(String& html) {
  char buf[64];
  uint16_t seen = 0;
  uint16_t nonzero = 0;
  uint16_t max_min = 0;
  for (uint8_t i = 0; i < BAL_MAX_CELLS; i++) {
    if (bal_demand[i] == BAL_NOT_SEEN) {
      continue;
    }
    seen++;
    if (bal_demand[i] != 0) {
      nonzero++;
      if (bal_demand[i] > max_min) {
        max_min = bal_demand[i];
      }
    }
  }

  html += "<h3>Cell balancing remaining (0x689 slot 0x0D)</h3>";
  // Running now and the 12V supply, from 0x309.
  html += "Balancing running now: ";
  html += bal_flag_seen ? (bal_running ? "yes" : "no") : "not reported";
  if (bms_12v_dV != 0) {
    snprintf(buf, sizeof(buf), ", BMS 12V supply %u.%uV", (unsigned)(bms_12v_dV / 10), (unsigned)(bms_12v_dV % 10));
    html += buf;
  }
  if (bal_flag_seen && !bal_running && nonzero > 0) {
    html += "<br>Time left but not running. Likely: ";
    html += bal_inhibit_hint();
  }
  html += "<br>";
  snprintf(buf, sizeof(buf), "%u/%u cells reported, %u with time left", (unsigned)seen,
           (unsigned)datalayer.battery.info.number_of_cells, (unsigned)nonzero);
  html += buf;
  if (nonzero == 0) {
    html += "<br>";
    return;
  }
  snprintf(buf, sizeof(buf), ", longest %uh%02um", (unsigned)(max_min / 60), (unsigned)(max_min % 60));
  html += buf;
  if (bal_have_sum) {
    snprintf(buf, sizeof(buf), ", last full sweep %lu min in total", (unsigned long)bal_last_sum);
    html += buf;
  }

  // Only the cells with time remaining are listed, as "cell: remaining",
  // flowing into columns.
  html += "<div style='columns: 4 120px; font-family: monospace;'>";
  for (uint8_t i = 0; i < BAL_MAX_CELLS; i++) {
    if (bal_demand[i] == BAL_NOT_SEEN || bal_demand[i] == 0) {
      continue;
    }
    snprintf(buf, sizeof(buf), "%u: %uh%02um<br>", (unsigned)(i + 1), (unsigned)(bal_demand[i] / 60),
             (unsigned)(bal_demand[i] % 60));
    html += buf;
  }
  html += "</div>";
}

static uint32_t be32(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// One page of DID 0xB0E5 (see BAL_STATUS_LEN). Page 6 changes are logged.
void Mg4Battery::record_bal_status(const uint8_t* data, uint16_t length) {
  if (length < BAL_STATUS_LEN) {
    return;
  }
  bal_status_polls++;
  const uint32_t page = be32(data);
  if (page < 1 || page > BAL_STATUS_PAGES) {
    return;
  }
  uint32_t* w = bal_page[page - 1];
  if (page == BAL_CELL_SOC_PAGE) {
    const uint32_t max_pct = be32(data + 12);
    const uint32_t min_pct = be32(data + 16);
    if (!bal_page_seen[page - 1] || max_pct != w[2] || min_pct != w[3]) {
      logging.printf("[MG4] BMS per-cell SoC max %lu%% min %lu%%, pack %lu%%\n", (unsigned long)max_pct,
                     (unsigned long)min_pct, (unsigned long)be32(data + 20));
    }
  } else if (page == BAL_GATE_PAGE) {
    const uint32_t sleep_s = be32(data + 4);
    const uint32_t valid = be32(data + 8);
    if (!bal_page_seen[page - 1] || sleep_s != w[0] || valid != w[1]) {
      logging.printf("[MG4] BMS slept %lus before this wake (valid flag %lu), rest %lus\n", (unsigned long)sleep_s,
                     (unsigned long)valid, (unsigned long)be32(data + 20));
    }
  }
  for (uint8_t k = 0; k < BAL_STATUS_WORDS; k++) {
    w[k] = be32(data + 4 + 4 * k);
  }
  bal_page_seen[page - 1] = true;
}

static void append_hms(String& html, uint32_t s) {
  char buf[24];
  snprintf(buf, sizeof(buf), "%luh%02lum%02lus", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60),
           (unsigned long)(s % 60));
  html += buf;
}

// Sleep and rest from 0xB0E5 page 6, and whether each is enough to balance.
void Mg4Battery::render_sleep_rest_html(String& html) {
  const uint8_t g = BAL_GATE_PAGE - 1;
  if (!bal_page_seen[g]) {
    html += "Sleep before this wake: N/A<br>Rest time: N/A<br>";
    return;
  }
  const uint32_t sleep_s = bal_page[g][0];
  const uint32_t rest_s = bal_page[g][4];
  const bool sleep_ok = bal_page[g][1] != 0 && sleep_s >= BAL_MIN_SLEEP_S;
  html += "Sleep before this wake: ";
  append_hms(html, sleep_s);
  html += sleep_ok ? " (valid: balancing can be planned)" : " (not valid: no new balancing this wake)";
  html += "<br>Rest time: ";
  append_hms(html, rest_s);
  html += rest_s >= BAL_TOP_REST_S ? " (>= 30 min)" : " (< 30 min: no top-of-charge balancing yet)";
  html += "<br>";
}

// Per-cell SoC max - min from 0xB0E5 page 1, and whether it is enough for
// top-of-charge balancing.
void Mg4Battery::render_cell_soc_spread_html(String& html) {
  const uint8_t c = BAL_CELL_SOC_PAGE - 1;
  if (!bal_page_seen[c]) {
    html += "Cell SoC imbalance: N/A<br>";
    return;
  }
  char buf[80];
  const uint32_t max_pct = bal_page[c][2];
  const uint32_t min_pct = bal_page[c][3];
  // Whole-% values: the true spread is within 1 % of max - min.
  const uint32_t spread_pct = max_pct > min_pct ? max_pct - min_pct : 0;
  snprintf(buf, sizeof(buf), "Cell SoC imbalance: %lu%% (max %lu%%, min %lu%%): ", (unsigned long)spread_pct,
           (unsigned long)max_pct, (unsigned long)min_pct);
  html += buf;
  if (spread_pct + 1 <= BAL_TOP_SPREAD_PCT) {
    html += "&lt; 1% (too small for top-of-charge balancing)";
  } else if (spread_pct >= BAL_TOP_SPREAD_PCT + 1) {
    html += "&gt;= 1% (enough for top-of-charge balancing)";
  } else {
    html += "0-2% (whole-% values: can't tell if it is &gt;= 1%)";
  }
  html += "<br>";
}

// ---- Per-cell SoC re-learn (DID 0xB094) ----

// What the BMS will learn from these cell voltages, or nullptr if they are
// in the useful window. Assumes rested cells (OCV).
const char* Mg4Battery::relearn_hint(uint16_t max_mV, uint16_t min_mV) const {
  if (!is_lfp()) {
    return nullptr;  // these are about the LFP curve
  }
  if (min_mV >= RELEARN_OCV_FULL_MV) {
    return "every cell is at or above 3.419 V and reads 100%, so no spread is learnt (let the cells rest)";
  }
  if (max_mV <= RELEARN_LOWER_KNEE_MV) {
    return nullptr;  // every cell is on the steep lower part
  }
  if (min_mV <= RELEARN_PLATEAU_TOP_MV) {
    return "the lowest cell is on the flat part of the OCV curve, so the spread is overstated";
  }
  if (max_mV >= RELEARN_OCV_FULL_MV) {
    return "the highest cell reads 100% (at or above 3.419 V), so the spread may be understated";
  }
  return nullptr;
}

void Mg4Battery::relearn_finish(bool ok, const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  vsnprintf(relearn_result, sizeof(relearn_result), fmt, args);
  va_end(args);
  relearn_state = ok ? Relearn::DONE : Relearn::FAILED;
  relearn_at_ms = last_tick_ms;
  logging.printf("[MG4] Cell SoC re-learn %s: %s\n", ok ? "done" : "not done", relearn_result);
}

// Runs on the CAN task: checks the request against the pack state and starts
// the UDS sequence.
void Mg4Battery::relearn_tick(unsigned long now_ms) {
  if (!relearn_requested) {
    return;
  }
  relearn_requested = false;
  if (relearn_state == Relearn::RUNNING) {
    return;
  }
  const uint16_t max_mV = datalayer.battery.status.cell_max_voltage_mV;
  const uint16_t min_mV = datalayer.battery.status.cell_min_voltage_mV;
  if (is_sleeping() || contactorState == ContactorState::WAKING || contactorState == ContactorState::WAITING_FOR_PACK) {
    relearn_finish(false, "the BMS is not awake");
    return;
  }
  if (cell_voltage_freshness <= 0) {
    relearn_finish(false, "no fresh cell voltages from the BMS");
    return;
  }
  if (!shutdown_current_idle()) {
    const int16_t dA = datalayer.battery.status.current_dA;
    const unsigned abs_dA = (unsigned)(dA < 0 ? -dA : dA);
    relearn_finish(false, "current is %s%u.%u A, the cells must be at rest (under 1 A)", dA < 0 ? "-" : "", abs_dA / 10,
                   abs_dA % 10);
    return;
  }
  const unsigned below_mV = is_lfp() ? RELEARN_MAX_CELL_MV : MAX_CELL_VOLTAGE_NMC_MV;
  if (max_mV >= below_mV || min_mV <= RELEARN_MIN_CELL_MV) {
    relearn_finish(false, "cells must be between 1.5 and %u.%02u V (now %u-%u mV)", below_mV / 1000,
                   below_mV % 1000 / 10, (unsigned)min_mV, (unsigned)max_mV);
    return;
  }
  if (!start_relearn(now_ms, max_mV, min_mV)) {
    relearn_finish(false, "another UDS request is queued, try again");
  }
}

// Queues a write of one of the SoC DIDs; soc_write_state follows it.
bool Mg4Battery::start_soc_write(uint16_t did, uint16_t value) {
  if (soc_write_state == Relearn::RUNNING || !start_sequence(RELEARN_START)) {
    return false;
  }
  soc_write_did = did;
  soc_write_value = value;
  soc_write_state = Relearn::RUNNING;
  soc_write_error[0] = 0;
  return true;
}

bool Mg4Battery::start_relearn(unsigned long now_ms, uint16_t max_mV, uint16_t min_mV) {
  if (!start_soc_write(RELEARN_DID, RELEARN_VALUE)) {
    return false;
  }
  relearn_state = Relearn::RUNNING;
  relearn_at_ms = now_ms;
  relearn_max_mV = max_mV;
  relearn_min_mV = min_mV;
  relearn_soc_cp = bms_soc_centipercent;
  relearn_result[0] = 0;
  logging.printf("[MG4] Cell SoC re-learn: sending (cells %u-%u mV)\n", (unsigned)min_mV, (unsigned)max_mV);
  return true;
}

void Mg4Battery::soc_write_finish(bool ok, const char* fmt, ...) {
  char result[sizeof(relearn_result)];
  va_list args;
  va_start(args, fmt);
  vsnprintf(result, sizeof(result), fmt, args);
  va_end(args);
  if (!ok) {
    snprintf(soc_write_error, sizeof(soc_write_error), "%.*s", (int)sizeof(soc_write_error) - 1, result);
  }
  soc_write_state = ok ? Relearn::DONE : Relearn::FAILED;
  if (soc_write_did == RELEARN_DID) {
    relearn_finish(ok, "%s", result);
  } else {
    logging.printf("[MG4] Set SoC to %u.%u%% %s: %s\n", soc_write_value / 10, soc_write_value % 10,
                   ok ? "done" : "not done", result);
  }
}

void Mg4Battery::on_uds_sequence_step(uint16_t state, uint8_t sid, const uint8_t* data, uint16_t len) {
  if (state >= CLOCK_START && state <= CLOCK_WRITE) {
    clock_sequence_step(state, sid, data, len);
    return;
  }
  static const uint8_t EXTENDED_SESSION[] = {0x03};
  const uint8_t write[] = {(uint8_t)(soc_write_did >> 8), (uint8_t)soc_write_did, (uint8_t)(soc_write_value >> 8),
                           (uint8_t)soc_write_value};
  const uint8_t nrc = (sid == 0x7F && len >= 3) ? data[2] : 0;
  switch (state) {
    case RELEARN_START:
      if (!send_sequence_message(RELEARN_SESSION, SID::DiagnosticSessionControl, EXTENDED_SESSION,
                                 sizeof(EXTENDED_SESSION), RELEARN_SESSION_TIMEOUT, 2)) {
        soc_write_finish(false, "could not send the session request");
      }
      break;
    case RELEARN_SESSION:
      if (sid != 0x50) {
        soc_write_finish(false, "extended session refused (NRC %02X)", nrc);
      } else if (!send_sequence_message(RELEARN_WRITE, SID::WriteDataByIdentifier, write, sizeof(write),
                                        RELEARN_WRITE_TIMEOUT, 1)) {
        soc_write_finish(false, "could not send the write");
      }
      break;
    case RELEARN_WRITE: {
      const char* hint = relearn_hint(relearn_max_mV, relearn_min_mV);
      if (sid == 0x6E && soc_write_did != RELEARN_DID) {
        soc_write_finish(true, "accepted");
      } else if (sid == 0x6E) {
        soc_write_finish(true, "accepted at %u-%u mV, SoC was %u.%u%%%s%s", (unsigned)relearn_min_mV,
                         (unsigned)relearn_max_mV, relearn_soc_cp / 100, relearn_soc_cp % 100 / 10, hint ? ": " : "",
                         hint ? hint : "");
      } else if (nrc == 0x33) {
        soc_write_finish(false, "security access denied (NRC 33), the unlock failed");
      } else if (nrc == 0x22) {
        soc_write_finish(false, "conditions not correct (NRC 22)");
      } else {
        soc_write_finish(false, "write refused (NRC %02X)", nrc);
      }
      break;
    }
    default:
      break;
  }
}

void Mg4Battery::on_uds_sequence_timeout(uint16_t state) {
  if (state == RELEARN_SESSION || state == RELEARN_WRITE) {
    soc_write_finish(false, "no response from the BMS to the %s",
                     state == RELEARN_SESSION ? "session request" : "write");
  } else if (state >= CLOCK_SESSION && state <= CLOCK_WRITE) {
    clock_finish(false, "no response from the BMS to the %s",
                 state == CLOCK_SESSION ? "session request" : (state == CLOCK_READ ? "clock read" : "clock write"));
  }
}

void Mg4Battery::render_relearn_html(String& html) {
  char buf[64];
  html += "Cell SoC re-learn: ";
  switch (relearn_state) {
    case Relearn::IDLE:
      html += "not run since startup";
      break;
    case Relearn::RUNNING:
      html += "running";
      break;
    case Relearn::DONE:
    case Relearn::FAILED: {
      const unsigned long ago_s = (last_tick_ms - relearn_at_ms) / 1000;
      html += relearn_state == Relearn::DONE ? "done, " : "not done, ";
      html += relearn_result;
      snprintf(buf, sizeof(buf), " (%lu min ago)", ago_s / 60);
      html += buf;
      break;
    }
  }
  if (relearn_state != Relearn::RUNNING && cell_voltage_freshness > 0) {
    const char* hint =
        relearn_hint(datalayer.battery.status.cell_max_voltage_mV, datalayer.battery.status.cell_min_voltage_mV);
    if (hint) {
      html += "<br>Re-learn now: ";
      html += hint;
    }
  }
  html += "<br>";
}

// Sleep, rest and the per-cell SoC spread are in the summary.
void Mg4Battery::render_bal_status_html(String& html) {
  char buf[128];
  html += "<h3>Balancing gate (0xB0E5)</h3>";
  if (bal_status_polls == 0) {
    html += "N/A<br>";
    return;
  }
  const uint8_t c = BAL_CELL_SOC_PAGE - 1;
  if (bal_page_seen[c]) {
    snprintf(buf, sizeof(buf), "Pack SoC: %lu%% (snapshot %lu)<br>", (unsigned long)bal_page[c][4],
             (unsigned long)bal_page[c][1]);
    html += buf;
  } else {
    html += "Waiting for page 1<br>";
  }
  const uint8_t g = BAL_GATE_PAGE - 1;
  if (bal_page_seen[g]) {
    snprintf(buf, sizeof(buf), "SoC gained charging in the previous session: %lu%%<br>", (unsigned long)bal_page[g][2]);
    html += buf;
  } else {
    html += "Waiting for page 6<br>";
  }
  // All pages raw, for the fields not decoded yet.
  html += "<div style='font-family: monospace;'>";
  for (uint8_t p = 0; p < BAL_STATUS_PAGES; p++) {
    if (!bal_page_seen[p]) {
      continue;
    }
    snprintf(buf, sizeof(buf), "page %u: %lu %lu %lu %lu %lu<br>", (unsigned)(p + 1), (unsigned long)bal_page[p][0],
             (unsigned long)bal_page[p][1], (unsigned long)bal_page[p][2], (unsigned long)bal_page[p][3],
             (unsigned long)bal_page[p][4]);
    html += buf;
  }
  html += "</div>";
}
