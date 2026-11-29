#include "FIAT-500E-BATTERY.h"
#include <Arduino.h>
#include "../communication/can/comm_can.h"
#include "../communication/contactorcontrol/comm_contactorcontrol.h"
#include "../datalayer/datalayer.h"
#include "../devboard/utils/events.h"
#include "../devboard/utils/logging.h"

#ifndef SMALL_FLASH_DEVICE

/* Fiat 500e (2020+, FCA "500BEV", 42 kWh) battery pack, BPCM on the vehicle CAN bus.

Everything below was worked out by running the BPCM firmware (TC275, "pf1/pf2 ori vvdi.bin") in the
TriCore emulator in this directory and tracing it; see README.md "Drive close" and the configs
vehicle.cfg / close.cfg, which are the reference for what the pack needs. Not yet tested on a real
pack.

Hardware the pack needs besides CAN (see README "Resolving DTCs with in-vehicle inputs"):
  - 12 V supply and the wake input (KL15 / ignition line on the BPCM connector).
  - HVIL loop: the BPCM drives its own ~88 Hz PWM out and reads it back on two inputs, so the loop just
    has to be closed through the HV connectors (open loop -> P0A0C / P1AE3, no close).
  - The hardwired EVCU contactor command (HVBS pin 5, 3.5 ms PWM, 70 % close / 30 % open) is NOT
    needed to close; leaving it open only sets U1486.

Vehicle side (sent here every 20 ms): 0x0B4, 0x108, 0x1D8, each with a 4-bit counter in the high
nibble of the byte before the CRC and a CRC-8 SAE J1850 (poly 0x1D, init 0xFF, xorout 0xFF) over the
bytes before it. Missing 0x1D8 -> U0293; missing 0x0B4 -> U0293 family, and no contactor operation.
  - 0x0B4 byte 2 bits 7:5 = power mode. 3 (run) is required for the close; 1 (accessory) never closes,
    2 (OFF) makes the BPCM run its key-off check and go to sleep (it stops talking), so it is never sent.
  - 0x1D8 byte 4 bits 7:5 (COM signal 0xFC) = contactor request: 1 = precharge and close, 0 = normal
    open (BPCM keeps running), 2 = emergency open (sets fault mode 110).
  Close sequence: precharge contactor, negative, positive, precharge off; ~0.3 s from request to
  closed when the HV bus precharges normally (P0C78 "precharge time too long" otherwise).

UDS: requests 0x7E7, responses 0x7EF (11-bit). All reads below work in the default session.
Clearing DTCs (14 FF FF FF) is refused with NRC 0x22 while the contactors are requested, so clear
them with the contactors open.

BPCM broadcast frames (can0): 0x0E0 0x107 0x150 0x151 0x1D0 0x220 0x2C3 0x2C4 0x2C6 0x305 0x306
0x307 0x312 0x352 0x353 0x354 0x356 0x3E8 0x3EA 0x3EB 0x3EC 0x3ED 0x63F. Decoded so far:
  - 0x220: bytes 0-1 / 2-3 / 4-5 (13 bits, big-endian) = average / max / min cell voltage, mV.
  - 0x150 (10 ms, E2E: CRC in byte 7 over bytes 0-6, counter in byte 6 bits 7:4): byte 5 bits 2:0 =
    contactor state, 0 open / 1 precharging / 2 closed / 3 precharge failed / 4 locked out.
    Also, from the firmware's COM signal table: bytes 1-2 (14 bits) current, 0.1 A - 512.1 A; bytes 3-4
    (12 bits) HV voltage, 0.1 V + 180 V; byte 5 bits 4:3 / byte 3 bits 7:6 = HVIL loop A / B (1 OK,
    2 interrupted, 3 fault); byte 6 bits 1:0 / 3:2 = two isolation results (0 none, 1 OK, 2 fault).
  - 0x2C4 (1 s): byte 7 = balancing status, 0x01 idle / 0x04 balancing (0x00 during start-up);
    bytes 0-6 always 0 in the real log and in emulation.
  - 0x306: byte 2 = SOH (combined), 0.2 %/bit + 50 %, 255 = invalid; byte 3 = SOH (resistance-based);
    bytes 4 / 5 = max / min cell SOC, 100/255 %; byte 6 bits 3:0 + byte 7 = pack SOC, 100/4095 %.
  - 0x307: bytes 4-6 = min / max / average temperature, deg C + 40.
  - 0x353: byte 4 bits 2:0 + byte 5 = present capacity, 0.1 Ah (2047 or byte 6 bit 6 = invalid).
  - 0x354: byte 0 bit 0 + byte 1 = pack max voltage, 1 V + 175 V; byte 4 bits 4:0 + byte 5 = cell max mV.
    Their ratio gives the variant: 460 V / 4.258 V = 108 (bench, this firmware), 409 V / 4.258 V = 96 (car).
  Pack voltage and the current used for control come from UDS.

Balancing is decided by the BPCM itself (cells >= 2 % SOC and >= 5 mV above the lowest cell for
225 s of a 300 s window; odd/even cells alternate every 3 s). It is reported by 0x2C4 byte 7
(0x04 = balancing) and DID A070 byte 26 (number of cells with a balance request). The per-cell
switch bitmap is only on the BPCM's second CAN bus (0x550/0x551), not read here.

Isolation: DID A016 = the BPCM's switched-resistor isolation measurement, kOhm, as two triples
(HV+ side, HV- side, total): bytes 0-5 = last result with the contactors closed, bytes 6-11 = last
result with them open; 4194 = not measured. These are the BPCM's own values before its calibration
curve (in emulation 1 MOhm reads ~1218, 2 MOhm ~2032, 10 MOhm ~8542). Its fault threshold (P1E1B)
is 500 Ohm/V after that curve.

SOH and present capacity come from 0x306 / 0x353 (OBDb also lists DID A029: SOH and nominal / present
capacity, not used here).
*/

uint8_t Fiat500eBattery::crc8_j1850(const uint8_t* data, uint8_t len) {
  uint8_t crc = 0xFF;
  for (uint8_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; b++) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x1D) : (uint8_t)(crc << 1);
    }
  }
  return crc ^ 0xFF;
}

void Fiat500eBattery::send_e2e_frame(CAN_frame& frame, uint8_t counter_byte, uint8_t crc_byte) {
  frame.data.u8[counter_byte] = (frame.data.u8[counter_byte] & 0x0F) | (uint8_t)(e2e_counter << 4);
  frame.data.u8[crc_byte] = crc8_j1850(frame.data.u8, crc_byte);
  transmit_can_frame(&frame);
}

void Fiat500eBattery::update_values() {
  datalayer_battery->info.number_of_cells = number_of_cells;
  datalayer_battery->info.max_design_voltage_dV = number_of_cells * MAX_CELL_VOLTAGE_MV / 100;
  datalayer_battery->info.min_design_voltage_dV = number_of_cells * MIN_CELL_VOLTAGE_MV / 100;
  // Present capacity from 0x353, else the nominal 60 Ah (108s1p) / 120 Ah (96s2p)
  uint32_t capacity_dAh = bc_capacity_dAh ? bc_capacity_dAh : (number_of_cells == MAX_CELLS ? 600 : 1200);
  datalayer_battery->info.total_capacity_Wh = capacity_dAh * number_of_cells * NOMINAL_CELL_VOLTAGE_MV / 10000;

  if (bc_soc_pptt != 0xFFFF) {
    datalayer_battery->status.real_soc = bc_soc_pptt;  // 0x306 pack SOC
  } else if (soc_raw != 0xFF) {                        // 0xFF = not read yet
    // 100/255 %/bit, as the SOC bytes of 0x306 (OBDb lists byte 3 of A010 as the pack SOC, byte 0 as the
    // lowest cell). Can read slightly over 100 % after a full charge.
    datalayer_battery->status.real_soc = min(soc_raw * 10000 / 255, 10000);
  }

  datalayer_battery->status.soh_pptt = bc_soh_pptt;

  if (pack_voltage_dV > 0) {
    datalayer_battery->status.voltage_dV = pack_voltage_dV;
  }

  // (raw - 0x8000) x 0.05 A, positive = charging (verified by the SOC counting up with it)
  datalayer_battery->status.current_dA = (int16_t)(((int32_t)current_raw - 0x8000) / 2);

  datalayer_battery->status.remaining_capacity_Wh = static_cast<uint32_t>(
      (static_cast<double>(datalayer_battery->status.real_soc) / 10000) * datalayer_battery->info.total_capacity_Wh);

  if (limits_valid && pack_voltage_dV > 0) {
    // Current limit (0.01 A) x pack voltage (0.1 V) -> W
    datalayer_battery->status.max_charge_power_W = (uint32_t)charge_limit_cA * pack_voltage_dV / 1000;
    datalayer_battery->status.max_discharge_power_W = (uint32_t)discharge_limit_cA * pack_voltage_dV / 1000;
  }

  if (temps_valid) {
    datalayer_battery->status.temperature_min_dC = temp_min_C * 10;
    datalayer_battery->status.temperature_max_dC = temp_max_C * 10;
  }

  // Prefer the 10 Hz broadcast cell min/max, fall back to UDS
  uint16_t max_mV = bc_cell_max_mV ? bc_cell_max_mV : cell_max_mV;
  uint16_t min_mV = bc_cell_min_mV ? bc_cell_min_mV : cell_min_mV;
  if (max_mV > 0 && max_mV < 5000) {
    datalayer_battery->status.cell_max_voltage_mV = max_mV;
  }
  if (min_mV > 0 && min_mV < 5000) {
    datalayer_battery->status.cell_min_voltage_mV = min_mV;
  }

  // Pack-internal contactors: the DC bus is live only when the BPCM reports closed. Guarded so the GPIO
  // contactor state machine stays authoritative when enabled.
  if (!contactor_control_enabled && battery_index == 1) {
    datalayer.system.status.dc_bus_live = bc_contactor_state_read && bc_contactor_state == 2;
  }

  if (bc_contactor_state == 3 || bc_contactor_state == 4) {
    // 3 = precharge failed, 4 = locked out: the BPCM will not close again until it restarts
    set_event(EVENT_PRECHARGE_FAILURE, bc_contactor_state);
  } else {
    clear_event(EVENT_PRECHARGE_FAILURE);
  }

  // ponytail: HVIL states are only shown in the HTML; EVENT_HVIL_FAILURE is an ERROR and the decode is
  // unconfirmed on a running pack. Raise it once a pack shows 1 with the loop closed and 2 with it open.

  if (bc_iso_state[0] == 2 || bc_iso_state[1] == 2) {
    set_event(EVENT_BATTERY_ISOLATION, 0, battery_index);
  } else {
    clear_event(EVENT_BATTERY_ISOLATION, battery_index);
  }

  if (contactor_enable_read && contactor_enable != 0xFF) {
    // The pack has its contactors disabled (service disable, stored when it was removed from a
    // vehicle); it will never close until DID A004 is written, see request_enable_contactors().
    set_event(EVENT_BATTERY_CAUTION, 0xA004, battery_index);
  } else {
    clear_event(EVENT_BATTERY_CAUTION, battery_index);
  }
}

template <typename T>
inline String& operator<<(String& str, const T& value) {
  str += value;
  return str;
}

String Fiat500eBattery::get_uds_info_html() {
  String content;
  content.reserve(1600);
  // clang-format off
  content << "<h4>SOC raw: "              << soc_raw            << " (0.4 %/bit)</h4>"
             "<h4>Current raw: "          << current_raw        << " (0x8000 = 0 A, 0.05 A/bit)</h4>"
             "<h4>Pack voltage: "         << pack_voltage_dV    << " dV</h4>"
             "<h4>Cell max / min (UDS): " << cell_max_mV << " / " << cell_min_mV << " mV</h4>"
             "<h4>Cell avg / max / min (0x220): " << bc_cell_avg_mV << " / " << bc_cell_max_mV << " / " << bc_cell_min_mV << " mV</h4>"
             "<h4>Charge / discharge current limit: " << charge_limit_cA / 100 << " / " << discharge_limit_cA / 100 << " A</h4>"
             "<h4>Temperature min / max: " << temp_min_C << " / " << temp_max_C << " &deg;C</h4>";
  content << "<h4>Contactors: ";
  if (!contactor_enable_read)        content << "enable flag (DID A004) not read yet";
  else if (contactor_enable == 0xFF) content << "enabled (DID A004 = FF)";
  else {
    char hex[4];
    snprintf(hex, sizeof(hex), "%02X", contactor_enable);
    content << "DISABLED for service (DID A004 = " << hex << ")";
  }
  content << "</h4>";
  if (enable_write != EnableWrite::NotNeeded) {
    content << "<h4>Contactor enable write (A004 = FF): ";
    if (enable_write == EnableWrite::Pending)       content << "in progress";
    else if (enable_write == EnableWrite::Done)     content << "accepted, power-cycle the pack for it to take effect";
    else if (enable_write == EnableWrite::TimedOut) content << "FAILED, no response";
    else {
      char hex[24];
      snprintf(hex, sizeof(hex), "%02X, NRC 0x%02X", enable_write_sid, enable_write_nrc);
      content << "REJECTED (request " << hex << ")";
    }
    content << "</h4>";
  }
  content << "<h4>Contactor state: ";
  if (!bc_contactor_state_read)       content << "not received yet";
  else if (bc_contactor_state == 0)   content << "open";
  else if (bc_contactor_state == 1)   content << "precharging";
  else if (bc_contactor_state == 2)   content << "closed";
  else if (bc_contactor_state == 3)   content << "precharge failed (restart the pack)";
  else if (bc_contactor_state == 4)   content << "locked out (restart the pack)";
  else                                content << "unknown (" << bc_contactor_state << ")";
  content << "</h4>";
  content << "<h4>Pack variant (0x354): " << number_of_cells << "s, capacity " << bc_capacity_dAh / 10 << "."
          << bc_capacity_dAh % 10 << " Ah (0x353)</h4>"
             "<h4>SOH (0x306): " << bc_soh_pptt / 100 << "." << (bc_soh_pptt / 10) % 10 << " %</h4>"
             "<h4>0x150 current / HV voltage (unverified): " << (int)bc_current_raw - 5121 << " dA / "
          << bc_voltage_raw + 1800 << " dV</h4>"
             "<h4>0x150 HVIL loop A / B: " << bc_hvil_state[0] << " / " << bc_hvil_state[1]
          << " (1 OK, 2 interrupted, 3 fault)</h4>"
             "<h4>0x150 isolation results: " << bc_iso_state[0] << " / " << bc_iso_state[1]
          << " (0 none, 1 OK, 2 fault)</h4>";
  content << "<h4>Balancing: ";
  if (!bc_balancing_status_read)          content << "status not received yet";
  else if (bc_balancing_status == 0x04)   content << "active";
  else if (bc_balancing_status == 0x01)   content << "inactive";
  else if (bc_balancing_status == 0x00)   content << "not reported yet (start-up)";
  else {
    char hex[8];
    snprintf(hex, sizeof(hex), "0x%02X", bc_balancing_status);
    content << "unknown status " << hex;
  }
  content << "</h4><h4>Cells balancing: ";
  if (balancing_cells_read) content << balancing_cells;
  else                      content << "not read yet";
  content << "</h4>";
  // Isolation (DID A016): the current value is the triple for the present contactor state (0x150)
  int now = (bc_contactor_state_read && bc_contactor_state == 2) ? 0 : 1;
  content << "<h4>Isolation now (contactors " << (now == 0 ? "closed" : "open") << "): ";
  if (!iso_valid[now]) content << "not measured yet";
  else content << iso_kohm[now][2] << " kOhm (HV+ " << iso_kohm[now][0] << " / HV- " << iso_kohm[now][1] << " kOhm)";
  content << "</h4><h4>Isolation lowest, contactors open: ";
  if (!iso_valid[1]) content << "not measured yet";
  else content << iso_min_kohm[1] << " kOhm";
  content << "</h4><h4>Isolation lowest, contactors closed: ";
  if (!iso_valid[0]) content << "not measured yet";
  else content << iso_min_kohm[0] << " kOhm";
  content << "</h4>";
  // clang-format on
  return content;
}

void Fiat500eBattery::handle_incoming_can_frame(CAN_frame rx_frame) {
  switch (rx_frame.ID) {
    case 0x220:  // cell voltages, 100 ms
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      bc_cell_avg_mV = ((rx_frame.data.u8[0] << 8) | rx_frame.data.u8[1]) & 0x1FFF;
      bc_cell_max_mV = ((rx_frame.data.u8[2] << 8) | rx_frame.data.u8[3]) & 0x1FFF;
      bc_cell_min_mV = ((rx_frame.data.u8[4] << 8) | rx_frame.data.u8[5]) & 0x1FFF;
      break;
    case 0x150:  // contactor state and safety status, 10 ms, E2E
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      if (crc8_j1850(rx_frame.data.u8, 7) != rx_frame.data.u8[7]) {
        datalayer_battery->status.CAN_error_counter++;
        break;
      }
      bc_contactor_state = rx_frame.data.u8[5] & 0x07;
      bc_contactor_state_read = true;
      bc_current_raw = (rx_frame.data.u8[1] & 0x3F) << 8 | rx_frame.data.u8[2];
      bc_voltage_raw = (rx_frame.data.u8[3] & 0x0F) << 8 | rx_frame.data.u8[4];
      bc_hvil_state[0] = (rx_frame.data.u8[5] >> 3) & 0x03;
      bc_hvil_state[1] = (rx_frame.data.u8[3] >> 6) & 0x03;
      bc_iso_state[0] = rx_frame.data.u8[6] & 0x03;
      bc_iso_state[1] = (rx_frame.data.u8[6] >> 2) & 0x03;
      break;
    case 0x306:  // SOC and SOH
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      {
        uint16_t soc = (rx_frame.data.u8[6] & 0x0F) << 8 | rx_frame.data.u8[7];
        if (soc != 0) {  // 0 only before the BPCM has filled it in
          bc_soc_pptt = (uint32_t)soc * 10000 / 4095;
        }
      }
      if (rx_frame.data.u8[2] != 0xFF) {
        bc_soh_pptt = rx_frame.data.u8[2] * 20 + 5000;
      }
      break;
    case 0x353:  // present capacity
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      {
        uint16_t capacity = (rx_frame.data.u8[4] & 0x07) << 8 | rx_frame.data.u8[5];
        if (capacity != 2047 && !(rx_frame.data.u8[6] & 0x40)) {
          bc_capacity_dAh = capacity;
        }
      }
      break;
    case 0x354:  // BPCM limits; pack max / cell max = cells in series
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      {
        uint32_t pack_max_V = ((rx_frame.data.u8[0] & 0x01) << 8 | rx_frame.data.u8[1]) + 175;
        uint32_t cell_max_mV = (rx_frame.data.u8[4] & 0x1F) << 8 | rx_frame.data.u8[5];
        if (cell_max_mV > 0) {
          uint32_t cells = (pack_max_V * 1000 + cell_max_mV / 2) / cell_max_mV;
          if (cells >= 90 && cells <= MAX_CELLS) {
            number_of_cells = cells;
          }
        }
      }
      break;
    case 0x2C4:  // byte 7: balancing status, 1 s
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      bc_balancing_status = rx_frame.data.u8[7];
      bc_balancing_status_read = true;
      break;
    case 0x0E0:
    case 0x107:
    case 0x151:
    case 0x1D0:
    case 0x2C3:
    case 0x2C6:
    case 0x305:
    case 0x307:
    case 0x312:
    case 0x352:
    case 0x356:
    case 0x3E8:
    case 0x3EA:
    case 0x3EB:
    case 0x3EC:
    case 0x3ED:
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      break;
    case 0x7EF:  // UDS responses
      datalayer_battery->status.CAN_battery_still_alive = CAN_STILL_ALIVE;
      handle_incoming_uds_can_frame(rx_frame);
      break;
    default:
      break;
  }
}

uint16_t Fiat500eBattery::handle_pid(uint16_t pid, uint32_t value, const uint8_t* data, uint16_t length) {
  switch (pid) {
    case DID_SOC:
      if (length >= 1) {
        soc_raw = data[0];
      }
      break;
    case DID_CURRENT:
      if (length >= 2) {
        current_raw = (data[0] << 8) | data[1];
      }
      break;
    case DID_VOLTAGES:
      if (length >= 2) {
        pack_voltage_dV = (data[0] << 8) | data[1];
      }
      break;
    case DID_CELL_MINMAX:
      if (length >= 6) {
        cell_max_mV = (data[2] << 8) | data[3];
        cell_min_mV = (data[4] << 8) | data[5];
      }
      break;
    case DID_LIMITS:
      if (length >= 12) {
        uint16_t lim[6];
        for (int i = 0; i < 6; i++) {
          lim[i] = (data[2 * i] << 8) | data[2 * i + 1];
        }
        // Three charge limits, then three discharge limits (short-term .. continuous); use the
        // most conservative of each.
        charge_limit_cA = min(lim[0], min(lim[1], lim[2]));
        discharge_limit_cA = min(lim[3], min(lim[4], lim[5]));
        limits_valid = true;
      }
      break;
    case DID_TEMPS:
      if (length >= 10) {
        int16_t tmin = 255, tmax = -255;
        for (int i = 0; i < 10; i++) {  // the 10 module sensors; the rest read 0x28 / 0x00
          int16_t t = (int16_t)data[i] - 40;
          tmin = min(tmin, t);
          tmax = max(tmax, t);
        }
        temp_min_C = tmin;
        temp_max_C = tmax;
        temps_valid = true;
      }
      break;
    case DID_CONTACTOR_ENABLE:
      if (length >= 1) {
        contactor_enable = data[0];
        contactor_enable_read = true;
        if (contactor_enable != 0xFF && !enable_write_attempted) {
          // Service disable set: write it back to enabled, once per boot.
          logging.printf("[Fiat 500e] Contactors disabled for service (DID A004 = %02X), attempting enable\n",
                         contactor_enable);
          request_enable_contactors();
        }
      }
      break;
    case DID_ISOLATION:
      if (length >= 12) {
        for (int set = 0; set < 2; set++) {  // bytes 0-5: contactors closed, 6-11: open
          const uint8_t* p = data + set * 6;
          uint16_t total = (p[4] << 8) | p[5];
          if (total == ISOLATION_NOT_MEASURED)
            continue;  // no result in this contactor state yet: keep the last one
          for (int i = 0; i < 3; i++)
            iso_kohm[set][i] = (p[2 * i] << 8) | p[2 * i + 1];
          iso_valid[set] = true;
          if (total < iso_min_kohm[set])
            iso_min_kohm[set] = total;
        }
      }
      break;
    case DID_BALANCING:
      if (length >= 27) {
        balancing_cells = data[26];
        balancing_cells_read = true;
      }
      break;
    default:
      if (pid >= DID_CELLS_FIRST && pid <= DID_CELLS_LAST && length >= 24) {
        int base = (pid - DID_CELLS_FIRST) * 12;
        for (int i = 0; i < 12 && base + i < number_of_cells; i++) {
          datalayer_battery->status.cell_voltages_mV[base + i] = (data[2 * i] << 8) | data[2 * i + 1];
        }
      }
      break;
  }

  // Sample the current every other request
  if (pid != DID_CURRENT) {
    return DID_CURRENT;
  }
  return 0;
}

void Fiat500eBattery::request_enable_contactors() {
  if (start_sequence(STATE_ENABLE_SESSION)) {
    enable_write_attempted = true;
    enable_write = EnableWrite::Pending;
  }
  // else another sequence (e.g. a DTC read) is queued; the next A004 read tries again.
}

void Fiat500eBattery::on_uds_sequence_step(uint16_t state, uint8_t sid, const uint8_t* data, uint16_t len) {
  if (sid == 0x7F) {  // negative response: data = 7F <request SID> <NRC>
    if (state == STATE_ENABLE_SESSION || state == STATE_ENABLE_WRITE) {
      enable_write = EnableWrite::Rejected;
      enable_write_sid = len >= 2 ? data[1] : 0;
      enable_write_nrc = len >= 3 ? data[2] : 0;
      logging.printf("[Fiat 500e] Contactor enable rejected: request %02X, NRC %02X\n", enable_write_sid,
                     enable_write_nrc);
    }
    return;  // STATE_ENABLE_DEFAULT: nothing to do, the session times out on its own
  }

  switch (state) {
    case STATE_ENABLE_SESSION: {
      if (sid == 0) {                  // sequence start
        const uint8_t session = 0x03;  // extended diagnostic session
        if (!send_sequence_message(STATE_ENABLE_SESSION, static_cast<SID>(0x10), &session, 1)) {
          // Couldn't send (bus busy / paused): allow the next A004 read to try again.
          enable_write_attempted = false;
          enable_write = EnableWrite::NotNeeded;
        }
      } else if (sid == 0x50) {
        const uint8_t write[] = {0xA0, 0x04, 0xFF};  // DID A004 = FF
        send_sequence_message(STATE_ENABLE_WRITE, static_cast<SID>(0x2E), write, sizeof(write));
      }
      break;
    }
    case STATE_ENABLE_WRITE:
      if (sid == 0x6E) {
        // Written to NvM; the BPCM reads it once at start-up, so it takes effect after a power cycle.
        // contactor_enable is left as last read; the PID scan reads A004 back.
        enable_write = EnableWrite::Done;
        logging.println("[Fiat 500e] Contactor enable written (A004 = FF), takes effect after a pack power cycle");
        const uint8_t session = 0x01;  // back to the default session
        send_sequence_message(STATE_ENABLE_DEFAULT, static_cast<SID>(0x10), &session, 1);
      }
      break;
    default:
      break;
  }
}

void Fiat500eBattery::on_uds_sequence_timeout(uint16_t state) {
  if (state == STATE_ENABLE_SESSION || state == STATE_ENABLE_WRITE) {
    enable_write = EnableWrite::TimedOut;
    logging.println("[Fiat 500e] Contactor enable failed: no response");
  }
}

void Fiat500eBattery::transmit_can(unsigned long currentMillis) {
  if (currentMillis - previousMillis20 >= 20) {
    previousMillis20 = currentMillis;
    e2e_counter = (e2e_counter + 1) & 0x0F;

    bool close =
        datalayer.system.status.inverter_allows_contactor_closing && (datalayer.system.status.system_status != FAULT);

    F5_0B4.data.u8[1] = close ? 0x04 : 0x00;  // HV request
    F5_0B4.data.u8[2] = 0x60;                 // power mode 3 (run), always: 2 would put the BPCM to sleep
    send_e2e_frame(F5_0B4, 5, 6);

    send_e2e_frame(F5_108, 6, 7);

    F5_1D8.data.u8[4] = close ? 0x20 : 0x00;  // contactor request: 1 = close, 0 = open
    send_e2e_frame(F5_1D8, 6, 7);
  }

  transmit_uds_can(currentMillis);
}

void Fiat500eBattery::setup(void) {
  strncpy(datalayer.system.info.battery_protocol, Name, 63);
  datalayer.system.info.battery_protocol[63] = '\0';
  // Variant-dependent values (cells, design voltages, capacity) are set in update_values()
  datalayer_battery->info.number_of_cells = number_of_cells;
  datalayer_battery->info.max_design_voltage_dV = number_of_cells * MAX_CELL_VOLTAGE_MV / 100;
  datalayer_battery->info.min_design_voltage_dV = number_of_cells * MIN_CELL_VOLTAGE_MV / 100;
  datalayer_battery->info.max_cell_voltage_mV = MAX_CELL_VOLTAGE_MV;
  datalayer_battery->info.min_cell_voltage_mV = MIN_CELL_VOLTAGE_MV;
  datalayer_battery->info.max_cell_voltage_deviation_mV = MAX_CELL_DEVIATION_MV;

  setup_uds(0x7E7, 0x7EF);
  static const uint16_t pid_scan_list[] = {
      DID_SOC,       DID_VOLTAGES,  DID_CELL_MINMAX, DID_LIMITS, DID_TEMPS, DID_CONTACTOR_ENABLE,
      DID_BALANCING, DID_ISOLATION, 0xA100,          0xA101,     0xA102,    0xA103,
      0xA104,        0xA105,        0xA106,          0xA107,     0xA108,
  };
  set_pid_scan_list(pid_scan_list, sizeof(pid_scan_list) / sizeof(pid_scan_list[0]));
}

#endif  // SMALL_FLASH_DEVICE
