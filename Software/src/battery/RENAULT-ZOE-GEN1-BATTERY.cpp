#include "RENAULT-ZOE-GEN1-BATTERY.h"
#include "../datalayer/datalayer.h"
#include "../devboard/utils/events.h"
#include "../devboard/webserver/BatteryHtmlRenderer.h"

/* Information in this file is based of the OVMS V3 vehicle_renaultzoe.cpp component 
https://github.com/openvehicles/Open-Vehicle-Monitoring-System-3/blob/master/vehicle/OVMS.V3/components/vehicle_renaultzoe/src/vehicle_renaultzoe.cpp
The Zoe BMS apparently does not send total pack voltage, so we use the polled 96x cellvoltages summed up as total voltage
Still TODO:
- Automatically detect what vehicle and battery size we are on (Zoe 22/41 , Kangoo 33, Fluence ZE 22/36)

 Do not change code below unless you are sure what you are doing */
void RenaultZoeGen1Battery::
    update_values() {  //This function maps all the values fetched via CAN to the correct parameters used for modbus
  datalayer_battery->status.soh_pptt = (LB_SOH * 100);  // Increase range from 99% -> 99.00%

  datalayer_battery->status.real_soc = (uint16_t)(LB_Display_SOC * 0.25f);  // 0.0025% per bit -> pptt (0.01% units)
  // Alternative: datalayer_battery->status.real_soc = (LB_SOC * 100); // Use raw BMS Chemical SOC% (0x654)

  datalayer_battery->status.current_dA = (((int32_t)LB_Current_raw * 10) / 4) - 5000;

  //Calculate the remaining Wh amount from SOC% and max Wh value.
  datalayer_battery->status.remaining_capacity_Wh = static_cast<uint32_t>(
      (static_cast<double>(datalayer_battery->status.real_soc) / 10000) * datalayer_battery->info.total_capacity_Wh);

  datalayer_battery->status.max_discharge_power_W = LB_Discharge_allowed_W;

  datalayer_battery->status.max_charge_power_W = LB_Regen_allowed_W;

  datalayer_battery->status.temperature_min_dC = LB_Cell_minimum_temperature * 10;
  datalayer_battery->status.temperature_max_dC = LB_Cell_maximum_temperature * 10;
  // Calculate total pack voltage on packs that require this. Only calculate once all cellvoltages have been read
  if (datalayer_battery->status.cell_voltages_mV[95] > 0) {
    calculated_total_pack_voltage_mV = 0;
    for (uint8_t i = 0; i < datalayer_battery->info.number_of_cells; ++i) {
      calculated_total_pack_voltage_mV += datalayer_battery->status.cell_voltages_mV[i];
    }
  }

  if (LB_Cell_minimum_voltage < 4400) {  //Value is initialized large for some reason
    datalayer_battery->status.cell_min_voltage_mV = LB_Cell_minimum_voltage;
  }

  if (LB_Cell_maximum_voltage < 4400) {  //Value is initialized large for some reason
    datalayer_battery->status.cell_max_voltage_mV = LB_Cell_maximum_voltage;
  }

  datalayer_battery->status.voltage_dV = ((calculated_total_pack_voltage_mV / 100));  // mV to dV

  if (sleep_active) {
    // Pre-balancing sleep: the LBC is deliberately silent and its last values are stale. Report no
    // power available, and keep the battery "alive" so the silence isn't flagged as a lost battery.
    datalayer_battery->status.max_discharge_power_W = 0;
    datalayer_battery->status.max_charge_power_W = 0;
    datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
  }
}

uint16_t RenaultZoeGen1Battery::handle_pid(uint16_t pid, uint32_t value, const uint8_t* data, uint16_t length) {
  // Called by the UDS superclass for every successful PID response. `data`
  // points at the raw value bytes, starting right after the echoed local
  // identifier (the response is `61 <local ID> <value...>`).
  switch (pid) {
    case GROUP1_CELLVOLTAGES_1_POLL:  // 0x41, cells 1-62
      if (length >= 124) {
        for (uint8_t cell = 0; cell < 62; cell++) {
          datalayer_battery->status.cell_voltages_mV[cell] = (data[cell * 2] << 8) | data[cell * 2 + 1];
        }
        // Cell 47 measurement is inbetween pack halves. If low, fuse blown
        if (datalayer_battery->status.cell_voltages_mV[47] < 100) {
          set_event(EVENT_BATTERY_FUSE, datalayer_battery->status.cell_voltages_mV[47], battery_index);

        } else {
          clear_event(EVENT_BATTERY_FUSE, battery_index);
        }
      }
      break;
    case GROUP2_CELLVOLTAGES_2_POLL:  // 0x42, cells 63-96
      if (length >= 68) {
        for (uint8_t cell = 0; cell < 34; cell++) {
          datalayer_battery->status.cell_voltages_mV[62 + cell] = (data[cell * 2] << 8) | data[cell * 2 + 1];
        }
      }
      break;
    case GROUP3_METRICS:  // 0x61, mileage + alltime energy
      if (length >= 17) {
        battery_mileage_in_km = (data[11] << 8) | data[12];
        kWh_from_beginning_of_battery_life = (data[15] << 8) | data[16];
      }
      break;
    case GROUP6_BALANCING: {  // 0x07, 18 bytes payload, 1 bit per cell (LSB-first bit order)
      uint8_t active = 0;
      for (uint8_t cell = 0; cell < 96; cell++) {
        if ((cell >> 3) >= length) {
          break;
        }
        bool is_balancing = (data[cell >> 3] >> (cell & 7)) & 0x01;
        datalayer_battery->status.cell_balancing_status.set(cell, is_balancing);
        if (is_balancing) {
          active++;
        }
      }
      balancing_cells_active = active;
      balancing_read_millis = millis();
      datalayer_battery->status.balancing_status = active ? BALANCING_STATUS_ACTIVE : BALANCING_STATUS_READY;
      break;
    }
    case GROUP4_MODULE_TEMPS:  // 0x04, 12 modules x [raw ADC hi, raw ADC lo, temp + 40]
      for (uint8_t module = 0; module < NUMBER_OF_MODULES; module++) {
        uint16_t offset = module * 3 + 2;
        if (offset >= length) {
          break;
        }
        module_temperature_C[module] = (data[offset] == 0xFF) ? MODULE_TEMP_UNKNOWN : (int16_t)data[offset] - 40;
      }
      break;
    default:  //Unknown PID, ignore
      break;
  }
  return 0;  //Continue scanning the PID list in order
}

void RenaultZoeGen1Battery::handle_incoming_can_frame(CAN_frame rx_frame) {
  // UDS frames (0x7BB replies) are handled by the superclass.
  if (handle_incoming_uds_can_frame(rx_frame)) {
    return;
  }

  switch (rx_frame.ID) {
    case 0x155: {  //10ms - Charging power, current and SOC - Confirmed sent by: Fluence ZE40, Zoe 22/41kWh, Kangoo 33kWh
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      // A gap in this 10 ms frame means the LBC was powered down and has just rebooted, which is
      // when it makes its balancing decision.
      unsigned long now = millis();
      if (lbc_wake_millis == 0) {
        lbc_wake_millis = now;  // first frame we've seen; the LBC may have been awake for a while
      } else if (now - last_lbc_frame_millis >= LBC_SILENCE_MS) {
        lbc_wake_millis = now;
        lbc_wake_seen = true;
        if (!sleep_active && (sleep_result == SLEEP_RESULT_WAITING || sleep_result == SLEEP_RESULT_NO_RESTART)) {
          sleep_result = SLEEP_RESULT_RESTARTED;
          sleep_restart_millis = now;
        }
      }
      last_lbc_frame_millis = now;
      LB_Charging_Power_W = rx_frame.data.u8[0] * 300;
      LB_Current_raw = ((rx_frame.data.u8[1] & 0x0F) << 8) | rx_frame.data.u8[2];
      LB_Severity1_flag = (rx_frame.data.u8[3] >> 2) & 0x03;
      LB_Severity2_flag = (rx_frame.data.u8[3] >> 4) & 0x03;
      LB_Display_SOC = ((rx_frame.data.u8[4] << 8) | rx_frame.data.u8[5]);
      break;
    }

    case 0x42E:  //NOTE: Not present on 41kWh battery!
      LB_Battery_Voltage = (((((rx_frame.data.u8[3] << 8) | (rx_frame.data.u8[4])) >> 5) & 0x3ff) * 0.5);  //0.5V/bit
      LB_Average_Temperature = (((((rx_frame.data.u8[5] << 8) | (rx_frame.data.u8[6])) >> 5) & 0x7F) - 40);
      break;
    case 0x424:  //100ms - Charge limits, Temperatures, SOH - Confirmed sent by: Fluence ZE40, Zoe 22/41kWh, Kangoo 33kWh
      LB_Heartbeat = rx_frame.data.u8[6];  // Alternates between 0x55 and 0xAA every 500ms (Same as on Nissan LEAF)
      if ((LB_Heartbeat != 0x55) && (LB_Heartbeat != 0xAA)) {
        datalayer_battery->status.CAN_error_counter++;
        break;
      }
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      LB_CUV = (rx_frame.data.u8[0] & 0x03);
      LB_HVBIR = (rx_frame.data.u8[0] & 0x0C) >> 2;
      LB_HVBUV = (rx_frame.data.u8[0] & 0x30) >> 4;
      LB_EOCR = (rx_frame.data.u8[0] & 0xC0) >> 6;
      LB_HVBOC = (rx_frame.data.u8[1] & 0x03);
      LB_HVBOT = (rx_frame.data.u8[1] & 0x0C) >> 2;
      LB_HVBOV = (rx_frame.data.u8[1] & 0x30) >> 4;
      LB_COV = (rx_frame.data.u8[1] & 0xC0) >> 6;
      LB_Regen_allowed_W = rx_frame.data.u8[2] * 500;
      LB_Discharge_allowed_W = rx_frame.data.u8[3] * 500;
      if (rx_frame.data.u8[4] != TEMPERATURE_INVALID) {  // 0x7F = not valid, keep the last good value
        LB_Cell_minimum_temperature = (rx_frame.data.u8[4] - 40);
      }
      LB_SOH = rx_frame.data.u8[5];
      if (rx_frame.data.u8[7] != TEMPERATURE_INVALID) {
        LB_Cell_maximum_temperature = (rx_frame.data.u8[7] - 40);
      }
      break;
    case 0x425:  //100ms Cellvoltages and kWh remaining - Confirmed sent by: Fluence ZE40 & Zoe Gen1
      LB_Severity3_flag = (rx_frame.data.u8[2] >> 2) & 0x03;
      LB_Cell_maximum_voltage = (((((rx_frame.data.u8[4] & 0x03) << 7) | (rx_frame.data.u8[5] >> 1)) * 10) + 1000);
      LB_Cell_minimum_voltage = (((((rx_frame.data.u8[6] & 0x01) << 8) | rx_frame.data.u8[7]) * 10) + 1000);
      break;
    case 0x427:  // NOTE: Not present on 41kWh battery!
      LB_kWh_Remaining = (((((rx_frame.data.u8[6] << 8) | (rx_frame.data.u8[7])) >> 6) & 0x3ff) * 0.1);
      break;
    case 0x445:                            //100ms - Confirmed sent by: Fluence ZE40 & Zoe Gen1
      LB_Heartbeat = rx_frame.data.u8[2];  // Alternates between 0x55 and 0xAA every 500ms (Same as on Nissan LEAF)
      if ((LB_Heartbeat != 0x55) && (LB_Heartbeat != 0xAA)) {
        datalayer_battery->status.CAN_error_counter++;
        break;
      }
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      break;
    case 0x654:  //SOC
      LB_SOC = rx_frame.data.u8[3];
      break;
    default:
      break;
  }
}

void RenaultZoeGen1Battery::initiate_balancing(uint32_t sleep_seconds) {
  sleep_cancel_request = false;
  sleep_request_s = sleep_seconds < MIN_BALANCING_SLEEP_S ? MIN_BALANCING_SLEEP_S : sleep_seconds;
}

void RenaultZoeGen1Battery::end_balancing() {
  sleep_request_s = 0;
  sleep_cancel_request = true;
}

void RenaultZoeGen1Battery::update_balancing_sleep(unsigned long currentMillis) {
  uint32_t request_s = sleep_request_s.exchange(0);
  if (request_s) {
    sleep_start_millis = currentMillis;
    sleep_end_millis = currentMillis + request_s * 1000UL;
    sleep_active = true;
    sleep_result = SLEEP_RESULT_ASLEEP;
    sleep_lbc_went_silent = false;
    sleep_lbc_silent_millis = 0;
    sleep_restart_millis = 0;
  }
  if (sleep_active && !sleep_lbc_went_silent && currentMillis - last_lbc_frame_millis >= LBC_SILENCE_MS &&
      currentMillis - sleep_start_millis >= LBC_SILENCE_MS) {
    sleep_lbc_went_silent = true;
    sleep_lbc_silent_millis = last_lbc_frame_millis;
  }
  if (sleep_cancel_request.exchange(false) && sleep_active) {
    sleep_end_millis = currentMillis;
  }
  if (sleep_active && (long)(currentMillis - sleep_end_millis) >= 0) {
    // Wake: resume the vehicle frames immediately. The first one cold-boots the LBC.
    sleep_active = false;
    sleep_woke_millis = currentMillis;
    // Still transmitting at the end means it never powered down (or was woken again and stayed up).
    bool silent_now = currentMillis - last_lbc_frame_millis >= LBC_SILENCE_MS;
    if (!sleep_lbc_went_silent) {
      sleep_result = SLEEP_RESULT_STAYED_AWAKE;
    } else if (silent_now) {
      sleep_result = SLEEP_RESULT_WAITING;
    } else {
      sleep_result = SLEEP_RESULT_WOKEN_EARLY;  // powered down, then restarted before we resumed
      sleep_restart_millis = lbc_wake_millis;
    }
    previousMillis100 = currentMillis - INTERVAL_100_MS;
  }
}

void RenaultZoeGen1Battery::transmit_can(unsigned long currentMillis) {
  update_balancing_sleep(currentMillis);
  if (sleep_result == SLEEP_RESULT_WAITING && currentMillis - sleep_woke_millis >= LBC_RESTART_TIMEOUT_MS) {
    sleep_result = SLEEP_RESULT_NO_RESTART;
  }
  if (sleep_active) {
    return;  // total silence (no vehicle frames, no diagnostics) so the LBC powers down
  }

  // Send 100ms CAN Message (the BMS only answers diagnostic requests while it
  // receives this wakeup frame)
  if (currentMillis - previousMillis100 >= INTERVAL_100_MS) {
    previousMillis100 = currentMillis;
    transmit_can_frame(&ZOE_423);

    if ((counter_423 / 5) % 2 == 0) {  // Alternate every 5 messages between these two
      ZOE_423.data.u8[4] = 0xB2;
      ZOE_423.data.u8[6] = 0xB2;
    } else {
      ZOE_423.data.u8[4] = 0x5D;
      ZOE_423.data.u8[6] = 0x5D;
    }
    counter_423 = (counter_423 + 1) % 10;

    // Broadcast 100ms vehicle frames (PEB Inverter 0x19F, EVC Power Mux 0x426, EVC Status 0x436)
    // Rolling 4-bit sequence counter (cycles 0-15)
    ZOE_19F_INVERTER.data.u8[3] = (zoe_19F_counter++ & 0x0F);
    transmit_can_frame(&ZOE_19F_INVERTER);

    transmit_can_frame(&ZOE_426_POWER_MUX);

    transmit_can_frame(&ZOE_436_VEHICLE_STATUS);
  }

  // Update EVC 0x436 vehicle runtime clock every 60s
  if (currentMillis - previousMillis60000_436 >= INTERVAL_60_S) {
    previousMillis60000_436 = currentMillis;
    zoe_436_counter++;
    ZOE_436_VEHICLE_STATUS.data.u8[2] = (zoe_436_counter >> 8) & 0xFF;
    ZOE_436_VEHICLE_STATUS.data.u8[3] = zoe_436_counter & 0xFF;
  }

  // Broadcast 1000ms BCM Gateway alive token
  if (currentMillis - previousMillis1000_69f >= INTERVAL_1_S) {
    previousMillis1000_69f = currentMillis;
    transmit_can_frame(&ZOE_69F_BCM_GATEWAY);
  }

  // UDS PID polling and DTC handling
  transmit_uds_can(currentMillis);
}

template <typename T>
inline String& operator<<(String& str, const T& value) {
  str += value;
  return str;
}

String RenaultZoeGen1Battery::get_uds_info_html() {
  String content;
  content.reserve(360);

  // clang-format off
  content << "Cell Under Voltage: " << (LB_CUV >= 2 ? "FAULT" : "OK") << "<br>"
             "Cell Over Voltage: " << (LB_COV >= 2 ? "FAULT" : "OK") << "<br>"
             "Pack Under Voltage: " << (LB_HVBUV >= 2 ? "FAULT" : "OK") << "<br>"
             "Pack Over Voltage: " << (LB_HVBOV >= 2 ? "FAULT" : "OK") << "<br>"
             "Pack Over Current: " << (LB_HVBOC >= 2 ? "FAULT" : "OK") << "<br>"
             "Over Temp: " << (LB_HVBOT >= 2 ? "FAULT" : "OK") << "<br>"
             "Isolation: " << (LB_HVBIR >= 2 ? "FAULT" : "OK") << "<br>"
             "End Of Charge: " << (LB_EOCR >= 2 ? "YES" : "NO") << "<br>"
             "Battery Mileage: " << battery_mileage_in_km << " km<br>"
             "Lifetime Energy: " << kWh_from_beginning_of_battery_life << " kWh<br>";
  // clang-format on

  content << "Module Temps (&deg;C): ";
  for (uint8_t module = 0; module < NUMBER_OF_MODULES; module++) {
    if (module > 0) {
      content << ", ";
    }
    if (module_temperature_C[module] == MODULE_TEMP_UNKNOWN) {
      content << "-";
    } else {
      content << module_temperature_C[module];
    }
  }
  content << "<br>";

  append_balancing_html(content);

  return content;
}

// Open-circuit voltage -> SOC table, in mV.
// Entry n is the voltage of a cell at n % SOC.
const uint16_t RenaultZoeGen1Battery::OCV_TABLE_MV[100] = {
    3236, 3299, 3354, 3400, 3433, 3458, 3480, 3497, 3512, 3522,  // 0-9 %
    3529, 3534, 3538, 3543, 3549, 3557, 3568, 3580, 3592, 3603,  // 10-19 %
    3614, 3625, 3635, 3646, 3657, 3668, 3679, 3691, 3702, 3713,  // 20-29 %
    3724, 3736, 3747, 3757, 3767, 3776, 3784, 3792, 3800, 3807,  // 30-39 %
    3814, 3820, 3825, 3831, 3836, 3841, 3845, 3850, 3854, 3858,  // 40-49 %
    3862, 3866, 3870, 3875, 3879, 3884, 3888, 3893, 3899, 3905,  // 50-59 %
    3913, 3924, 3935, 3945, 3954, 3961, 3967, 3972, 3978, 3983,  // 60-69 %
    3989, 3994, 4000, 4006, 4011, 4016, 4021, 4026, 4031, 4035,  // 70-79 %
    4038, 4041, 4044, 4047, 4050, 4053, 4056, 4060, 4063, 4067,  // 80-89 %
    4071, 4075, 4080, 4085, 4091, 4098, 4105, 4113, 4123, 4135,  // 90-99 %
};

// Linear interpolation on the OCV table, clamped to 0..100 %, as the LBC does for each cell.
float RenaultZoeGen1Battery::cell_soc_pct(uint16_t cell_mV) {
  if (cell_mV <= OCV_TABLE_MV[0]) {
    return 0.0f;
  }
  for (uint8_t i = 1; i < 100; i++) {
    if (cell_mV < OCV_TABLE_MV[i]) {
      return (i - 1) + float(cell_mV - OCV_TABLE_MV[i - 1]) / float(OCV_TABLE_MV[i] - OCV_TABLE_MV[i - 1]);
    }
  }
  return 100.0f;
}

static void append_duration(String& s, unsigned long ms) {
  unsigned long total_s = ms / 1000;
  unsigned long h = total_s / 3600, m = (total_s / 60) % 60, sec = total_s % 60;
  if (h) {
    s << h << " h ";
  }
  s << m << " min " << sec << " s";
}

static const char* pass_fail(int8_t state) {  // 1 pass, 0 fail, -1 unknown
  return state > 0 ? "<b style='color:green'>PASS</b>" : state == 0 ? "<b style='color:red'>FAIL</b>" : "<b>WAIT</b>";
}

void RenaultZoeGen1Battery::append_balancing_html(String& content) {
  unsigned long now = millis();
  content << "<h4>Balancing</h4>";

  // Current state, from the 21 07 bitmap.
  content << "Cells balancing now: ";
  if (balancing_read_millis == 0) {
    content << "not read yet";
  } else if ((long)(balancing_read_millis - lbc_wake_millis) < (long)DECISION_DELAY_MS) {
    // Read before (or too soon after) the LBC woke: the bitmap is still empty until it decides.
    content << "decision pending";
  } else {
    content << (int)balancing_cells_active << " (read ";
    append_duration(content, now - balancing_read_millis);
    content << " ago)";
  }
  content << "<br>";

  content << "Conditions the LBC checks:<br>";

  // 1. Fault severity must be 0. Any active fault in the LBC's blocking list, or a stored class 1/2
  //    protected DTC (cleared only by the protected DTC clear), raises it.
  int8_t severity = -1;
  bool flags_valid = (LB_Severity1_flag == FLAG_NO || LB_Severity1_flag == FLAG_YES) &&
                     (LB_Severity2_flag == FLAG_NO || LB_Severity2_flag == FLAG_YES) &&
                     (LB_Severity3_flag == FLAG_NO || LB_Severity3_flag == FLAG_YES);
  if (flags_valid) {
    severity = LB_Severity3_flag == FLAG_YES   ? 3
               : LB_Severity2_flag == FLAG_YES ? 2
               : LB_Severity1_flag == FLAG_YES ? 1
                                               : 0;
  }
  content << "&nbsp;" << pass_fail(severity < 0 ? -1 : severity == 0) << " No blocking fault: ";
  if (severity < 0) {
    content << "waiting for 0x155/0x425";
  } else if (severity == 0) {
    content << "fault severity 0";
  } else {
    content << "fault severity " << (int)severity << " (balancing stopped; check DTCs below)";
  }
  content << "<br>";

  // 2. Pack SOC at least 40 % when the decision runs (below that the LBC reuses saved counters).
  //    The LBC compares a slightly different internal SOC from the one in 0x155; treat as approximate.
  //    Right after boot the LBC sends a placeholder (0xFFF8) until it has a value.
  uint16_t soc_tenths = LB_Display_SOC / 40;  // 0.0025 %/bit -> 0.1 %
  bool soc_valid = lbc_wake_millis != 0 && soc_tenths <= 1000;
  int8_t soc_ok = !soc_valid ? -1 : (soc_tenths >= BALANCING_MIN_PACK_SOC_PCT * 10);
  content << "&nbsp;" << pass_fail(soc_ok) << " Pack SOC &ge; " << (int)BALANCING_MIN_PACK_SOC_PCT << " %: ";
  if (soc_ok < 0) {
    content << "waiting for 0x155";
  } else {
    content << soc_tenths / 10 << "." << soc_tenths % 10 << " % (approximate)";
  }
  content << "<br>";

  // 3. Cell imbalance: a cell is bled if its OCV-derived SOC is more than 2 % above the lowest cell.
  //    Predicted from the polled cell voltages with the LBC's own table and rule.
  const uint8_t cells = datalayer_battery->info.number_of_cells;
  bool have_cells = cells == 96;
  for (uint8_t i = 0; have_cells && i < cells; i++) {
    uint16_t mv = datalayer_battery->status.cell_voltages_mV[i];
    have_cells = mv >= MIN_CELL_VOLTAGE_MV && mv <= MAX_CELL_VOLTAGE_MV;  // all read and plausible
  }
  uint8_t predicted = 0;
  float worst_excess = 0;
  if (have_cells) {
    float soc_min = 100.0f;
    for (uint8_t i = 0; i < cells; i++) {
      float s = cell_soc_pct(datalayer_battery->status.cell_voltages_mV[i]);
      if (s < soc_min) {
        soc_min = s;
      }
    }
    for (uint8_t i = 0; i < cells; i++) {
      float excess = cell_soc_pct(datalayer_battery->status.cell_voltages_mV[i]) - soc_min - BALANCING_DEAD_BAND_PCT;
      if (excess > 0) {
        predicted++;
        if (excess > worst_excess) {
          worst_excess = excess;
        }
      }
    }
  }
  content << "&nbsp;" << pass_fail(have_cells ? predicted > 0 : -1) << " Cells more than "
          << (int)BALANCING_DEAD_BAND_PCT << " % SOC above the lowest: ";
  if (!have_cells) {
    content << "waiting for all 96 cell voltages (or one is out of range)";
  } else {
    unsigned excess_tenths = (unsigned)(worst_excess * 10 + 0.5f);
    content << (int)predicted << " cell(s), worst " << excess_tenths / 10 << "." << excess_tenths % 10 << " % SOC over";
  }
  content << "<br>";

  // 4. The decision itself only runs ~2 s after the LBC wakes, or when a charge ends.
  content << "&nbsp;Decision made at LBC wake-up or end of charge. LBC ";
  if (lbc_wake_millis == 0) {
    content << "not heard yet";
  } else if (!lbc_wake_seen) {
    content << "already awake when we started (";
    append_duration(content, now - lbc_wake_millis);
    content << " ago); sleep to make it re-decide";
  } else {
    content << "woke ";
    append_duration(content, now - lbc_wake_millis);
    content << " ago";
  }
  content << "<br>";
  content << "&nbsp;Balancing then runs 30 min on / 30 min off until each cell's bleed time is used up "
             "(not visible on CAN).<br>";

  // Pre-balancing sleep.
  content << "Pre-balancing sleep: ";
  if (sleep_active) {
    content << "<b>asleep</b>, waking in ";
    append_duration(content, (long)(sleep_end_millis - now) > 0 ? sleep_end_millis - now : 0);
    content << " (LBC " << (now - last_lbc_frame_millis >= LBC_SILENCE_MS ? "powered down" : "still awake") << ")";
  } else if (sleep_woke_millis) {
    content << "woke ";
    append_duration(content, now - sleep_woke_millis);
    content << " ago";
  } else {
    content << "idle";
  }
  content << "<br>";

  // Did the last sleep work?
  if (sleep_result != SLEEP_RESULT_NONE && sleep_result != SLEEP_RESULT_ASLEEP) {
    // The bitmap reflects the new decision only if it was read long enough after the LBC restarted.
    bool decided =
        balancing_read_millis != 0 && (long)(balancing_read_millis - lbc_wake_millis) >= (long)DECISION_DELAY_MS;
    content << "Last sleep: ";
    switch (sleep_result) {
      case SLEEP_RESULT_STAYED_AWAKE:
        content << "<b style='color:red'>FAILED</b>: the LBC kept transmitting, so it never powered down and "
                   "made no new decision. Another device on the battery CAN bus may be keeping it awake.";
        break;
      case SLEEP_RESULT_WAITING:
        content << "<b>WAIT</b>: the LBC powered down; waiting for it to restart.";
        break;
      case SLEEP_RESULT_NO_RESTART:
        content << "<b style='color:red'>FAILED</b>: the LBC went silent but has not restarted ";
        append_duration(content, now - sleep_woke_millis);
        content << " after we resumed. It is probably still powered and hung; cycle its 12 V supply.";
        break;
      case SLEEP_RESULT_RESTARTED: {
        content << (decided ? "<b style='color:green'>OK</b>" : "<b>WAIT</b>") << ": the LBC was silent for ";
        append_duration(content, sleep_restart_millis - sleep_lbc_silent_millis);
        content << " and restarted ";
        append_duration(content, sleep_restart_millis - sleep_woke_millis);
        content << " after we resumed. ";
        if (decided) {
          content << "Fresh decision: " << (int)balancing_cells_active << " cell(s) balancing.";
        } else {
          content << "Waiting for its balancing decision.";
        }
        break;
      }
      case SLEEP_RESULT_WOKEN_EARLY:
        content << "<b style='color:orange'>PARTIAL</b>: the LBC powered down, but other traffic on the battery "
                   "CAN bus restarted it ";
        append_duration(content, sleep_restart_millis - sleep_start_millis);
        content << " into the sleep, so it decided after a shorter rest than requested. ";
        if (decided) {
          content << "Its decision: " << (int)balancing_cells_active << " cell(s) balancing.";
        } else {
          content << "Waiting to read its decision.";
        }
        break;
      default:
        break;
    }
    content << "<br>";
  }
}

void RenaultZoeGen1Battery::setup(void) {  // Performs one time setup at startup
  // UDS: send requests/flow control to 0x79B, accept replies from the BMS on 0x7BB.
  setup_uds(0x79B, 0x7BB);

  // The Zoe Gen1 BMS only speaks KWP2000-style one-byte local identifiers.
  set_pid_scan_mode(PidScanMode::OneByteLocalId);

  static const uint16_t pid_scan_list[] = {
      GROUP1_CELLVOLTAGES_1_POLL,  // Cells 1-62
      GROUP2_CELLVOLTAGES_2_POLL,  // Cells 63-96
      GROUP6_BALANCING,            // Balancing status bits
      GROUP4_MODULE_TEMPS,         // Per-module temperatures
      GROUP3_METRICS,              // Mileage + alltime energy
  };
  set_pid_scan_list(pid_scan_list, sizeof(pid_scan_list) / sizeof(pid_scan_list[0]));

  strncpy(datalayer.system.info.battery_protocol, Name, 63);
  datalayer.system.info.battery_protocol[63] = '\0';
  datalayer.system.status.battery_allows_contactor_closing = true;
  datalayer_battery->info.number_of_cells = 96;
  datalayer_battery->info.max_design_voltage_dV = MAX_PACK_VOLTAGE_DV;
  datalayer_battery->info.min_design_voltage_dV = MIN_PACK_VOLTAGE_DV;
  datalayer_battery->info.max_cell_voltage_mV = MAX_CELL_VOLTAGE_MV;
  datalayer_battery->info.min_cell_voltage_mV = MIN_CELL_VOLTAGE_MV;
  datalayer_battery->info.max_cell_voltage_deviation_mV = MAX_CELL_DEVIATION_MV;
}

void RenaultZoeGen1Battery::reset_DTC() {
  start_sequence(ZOE_STATE_CLEAR_START);
}

void RenaultZoeGen1Battery::on_uds_sequence_step(uint16_t state, uint8_t sid, const uint8_t* data, uint16_t len) {
  switch (state) {
    case ZOE_STATE_CLEAR_START:
      // Enter session 0xC0 first
      send_sequence_message(ZOE_STATE_CLEAR_SESSION, SID::DiagnosticSessionControl, (const uint8_t*)"\xC0", 1, 20, 2);
      break;
    case ZOE_STATE_CLEAR_SESSION:
      if (sid == UDS_RESPONSE_SID_OF(SID::DiagnosticSessionControl)) {
        // Do a standard DTC clear
        send_sequence_message(ZOE_STATE_CLEAR_NORMAL, SID::ClearDiagnosticInformation, (const uint8_t*)"\xFF\xFF\xFF",
                              3, 25, 2);
      }
      break;
    case ZOE_STATE_CLEAR_NORMAL:
      // Now do a protected-DTC clear using the routine
      send_sequence_message(ZOE_STATE_CLEAR_PROTECTED, SID::RoutineControl, (const uint8_t*)"\x05\x00", 2, 25, 2);
      break;
    case ZOE_STATE_CLEAR_PROTECTED:
      // Now re-read DTCs
      send_sequence_message(UDS_STATE_READ_DTC, SID::ReadDTCInformation, (const uint8_t*)"\x02\x09", 2, 20, 2);
      break;
  }
}
