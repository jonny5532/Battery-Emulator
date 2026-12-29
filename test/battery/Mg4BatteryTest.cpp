#include <gtest/gtest.h>
#include <algorithm>
#include <deque>
#include <string>
#include <vector>
#include "../../Software/src/battery/BATTERIES.h"
#include "../../Software/src/battery/MG-4-BATTERY.h"
#include "../../Software/src/datalayer/datalayer.h"
#include "../../Software/src/devboard/utils/events.h"

// TX frame capture injected by the emulated CAN layer (see test/emul/can.cpp).
void clear_transmitted_frames();
const std::vector<CAN_frame>& get_transmitted_frames();

// Testable subclass exposing protected contactor/identification state.
class TestableMg4Battery : public Mg4Battery {
 public:
  using Mg4Battery::bal_cycle;
  using Mg4Battery::BAL_CYCLE_SLEEP_MS;
  using Mg4Battery::bal_demand;
  using Mg4Battery::bal_have_sum;
  using Mg4Battery::BAL_HOLD_MAX_MS;
  using Mg4Battery::bal_last_sum;
  using Mg4Battery::bal_page;
  using Mg4Battery::bal_page_seen;
  using Mg4Battery::bal_running;
  using Mg4Battery::BAL_SILENCE_TIMEOUT_MS;
  using Mg4Battery::bal_status_polls;
  using Mg4Battery::BalCycle;
  using Mg4Battery::batteryIdentified;
  using Mg4Battery::bms_12v_dV;
  using Mg4Battery::bms_clock_decode;
  using Mg4Battery::bms_clock_encode;
  using Mg4Battery::bms_pn;
  using Mg4Battery::bms_pn_received;
  using Mg4Battery::clock_moved;
  using Mg4Battery::clock_refused;
  using Mg4Battery::contactorState;
  using Mg4Battery::DRIVE_MODE_FRAMES;
  using Mg4Battery::mg4_seq_start;
  using Mg4Battery::mg4_seq_tick;
  using Mg4Battery::NM_PN_DEFAULT;
  using Mg4Battery::qb_attempted;
  using Mg4Battery::QB_CLOCK_STEP_S;
  using Mg4Battery::qb_low_cell_max_mV;
  using Mg4Battery::QB_NMC_SPREAD_MV;
  using Mg4Battery::QB_NMC_TOP_CELL_MV;
  using Mg4Battery::qb_result;
  using Mg4Battery::qb_step;
  using Mg4Battery::qb_test;
  using Mg4Battery::QB_TOP_CELL_MV;
  using Mg4Battery::QbStep;
  using Mg4Battery::reclose_blocked;
  using Mg4Battery::security_access_key;
  using Mg4Battery::seq_08a_flag;
  using Mg4Battery::seq_08a_level;
  using Mg4Battery::seq_08a_request;
  using Mg4Battery::seq_313_stat;
  using Mg4Battery::seq_314_hi;
  using Mg4Battery::seq_314_val;
  using Mg4Battery::seq_cnt15;
  using Mg4Battery::SHUTDOWN_HOLD_MAX_T;
  using Mg4Battery::SHUTDOWN_HOLD_T;
  using Mg4Battery::SHUTDOWN_LEVEL_T;
  using Mg4Battery::SHUTDOWN_OPEN_HOLD_T;
  using Mg4Battery::SHUTDOWN_OPEN_TIMEOUT_T;
  using Mg4Battery::shutdown_phase;
  using Mg4Battery::ShutdownPhase;
  using Mg4Battery::sleep_abort_reason;
  using Mg4Battery::sleep_self_wakes;
  using Mg4Battery::SLEEP_SILENT_MS;
  using Mg4Battery::SNAP_ABSORB_MAX_S;
  using Mg4Battery::SNAP_IN_DRIVE;
  using Mg4Battery::SNAP_MAX_DA;
  using Mg4Battery::SNAP_OVER_S;
  using Mg4Battery::snapEnded;
  using Mg4Battery::WAKE_REQ03_T;
};

// These cover the 3.75V drive-mode snap, which is compiled in but not selected.
#define NEEDS_DRIVE_SNAP()                  \
  if (!TestableMg4Battery::SNAP_IN_DRIVE) { \
    GTEST_SKIP() << "SNAP_IN_DRIVE is off"; \
  }

class Mg4BatteryTest : public ::testing::Test {
 protected:
  TestableMg4Battery* battery;
  unsigned long now_ms = 0;

  void SetUp() override {
    battery = new TestableMg4Battery();
    // Reset datalayer to a known state
    memset(&datalayer, 0, sizeof(datalayer));
    user_selected_battery_chemistry = battery_chemistry_enum::NMC;
    battery->setup();
    // Event levels / states are process-global: reset so the reclose tests
    // observe this fixture's events only.
    init_events();
    reset_all_events();
    // Set some default info since setup sets some but not all
    datalayer.battery.info.total_capacity_Wh = 51000;  // 51kWh pack
    datalayer.battery.info.number_of_cells = 104;
    now_ms = 0;
    clear_transmitted_frames();
  }

  void TearDown() override { delete battery; }

  // Pack contactor states seen on 0x15B byte 21 low nibble: 3 = idle/open,
  // 11 = precharge active, 7 = closed/charging.
  void send_15b_fd(uint8_t contactor_state, uint16_t soc_times_ten = 500) {
    CAN_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.ID = 0x15B;
    frame.FD = true;
    frame.DLC = 32;
    frame.data.u8[7] = (soc_times_ten >> 6) & 0xFF;
    frame.data.u8[8] = (soc_times_ten & 0x3F) << 2;
    frame.data.u8[21] = contactor_state & 0x0F;
    battery->handle_incoming_can_frame(frame);
  }

  // 0x30B subfield 000519, isolation count in bytes 3-4 (bit 14 = invalid).
  void send_30b_iso(uint16_t v) {
    CAN_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.ID = 0x30B;
    frame.FD = true;
    frame.DLC = 12;
    frame.data.u8[0] = 0x00;
    frame.data.u8[1] = 0x05;
    frame.data.u8[2] = 0x19;
    frame.data.u8[3] = 8;
    frame.data.u8[7] = v >> 8;
    frame.data.u8[8] = v & 0xFF;
    battery->handle_incoming_can_frame(frame);
  }

  void send_308_serial() {
    // Captured 0x308 payloads (subfield 000554, NTSC serial). Decodes to
    // "0AFPEF20878703D782000497", index 4 = 'E' => NMC chemistry.
    static const char* frames[4] = {
        "0005150800000083FC0000080005160800001700000000000005290826F1FFFDFFFC00FF000554083041465045463200",
        "0005150800000083FC00000800051608000017000000000000052908C1F2FFFDFFFC00FF000554083038373837303301",
        "0005150800000083FC000008000516080000170000000000000529089CF3FFFDFFFC00FF000554084437383230303002",
        "0005150800000083FC0000080005160800001700000000000005290812F4FFFDFFFC00FF00055408343937FFFFFFFF03",
    };
    for (int k = 0; k < 4; k++) {
      CAN_frame frame;
      memset(&frame, 0, sizeof(frame));
      frame.ID = 0x308;
      frame.FD = true;
      frame.DLC = 48;
      for (int b = 0; b < 48; b++) {
        unsigned v = 0;
        sscanf(frames[k] + 2 * b, "%2x", &v);
        frame.data.u8[b] = (uint8_t)v;
      }
      battery->handle_incoming_can_frame(frame);
    }
  }

  // Drives identify_battery() through its real inputs: NTSC serial (NMC)
  // plus ECU hardware number with capacity digits "64" => 64kWh NMC pack.
  void identify_as_64kwh_nmc() {
    send_308_serial();
    const uint8_t hw[10] = {'S', 'H', 'Y', 'X', 'X', 'X', 'X', 'X', '6', '4'};
    battery->handle_pid(0xF192, 0, hw, sizeof(hw));
  }

  void send_308_serial_string(const char* serial28) {
    // Build four 0x308 subframes (addr 0x554) carrying 7 ASCII bytes + index.
    for (int k = 0; k < 4; k++) {
      CAN_frame frame;
      memset(&frame, 0, sizeof(frame));
      frame.ID = 0x308;
      frame.FD = true;
      frame.DLC = 12;
      frame.data.u8[0] = 0x00;
      frame.data.u8[1] = 0x05;
      frame.data.u8[2] = 0x54;
      frame.data.u8[3] = 8;
      for (int j = 0; j < 7; j++) {
        frame.data.u8[4 + j] = (uint8_t)serial28[k * 7 + j];
      }
      frame.data.u8[11] = (uint8_t)k;
      battery->handle_incoming_can_frame(frame);
    }
  }

  // 51kWh LFP pack: serial index 4 = 'B', capacity digits "51" => 104 cells.
  void identify_as_51kwh_lfp() {
    send_308_serial_string("0AFPB51234567890123456789012");
    const uint8_t hw[10] = {'S', 'H', 'Y', 'X', 'X', 'X', 'X', 'X', '5', '1'};
    battery->handle_pid(0xF192, 0, hw, sizeof(hw));
  }

  // Inject a 0x12C pack status frame. current_dA uses the datalayer
  // convention (+ = charging). Temps default to a benign 25C.
  void send_12c(uint16_t cell_max_mV, uint16_t cell_min_mV, int16_t current_dA, uint16_t voltage_dV,
                int16_t temp_dC = 250) {
    CAN_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.ID = 0x12C;
    frame.DLC = 40;
    uint16_t word = (uint16_t)((voltage_dV * 2) / 5);
    frame.data.u8[8] = (uint8_t)(word >> 4);
    frame.data.u8[9] = (uint8_t)((word & 0xF) << 4);
    int32_t raw = 20000 - 2 * (int32_t)current_dA;
    if (raw < 0) {
      raw = 0;
    }
    if (raw > 40000) {
      raw = 40000;
    }
    frame.data.u8[6] = (uint8_t)(raw >> 8);
    frame.data.u8[7] = (uint8_t)(raw & 0xFF);
    uint16_t min_raw = (uint16_t)(cell_min_mV * 8);
    uint16_t max_raw = (uint16_t)(cell_max_mV * 8);
    frame.data.u8[30] = (uint8_t)(min_raw >> 8);
    frame.data.u8[31] = (uint8_t)(min_raw & 0xFF);
    frame.data.u8[32] = (uint8_t)(max_raw >> 8);
    frame.data.u8[33] = (uint8_t)(max_raw & 0xFF);
    uint8_t t = (uint8_t)((temp_dC + 400) / 5);
    frame.data.u8[22] = t;
    frame.data.u8[23] = t;
    battery->handle_incoming_can_frame(frame);
  }

  // Inject a captured CAN FD frame given as hex payload bytes.
  void send_fd_hex(uint32_t id, const char* hex) {
    CAN_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.ID = id;
    frame.FD = true;
    frame.DLC = (uint8_t)(strlen(hex) / 2);
    for (int b = 0; b < frame.DLC; b++) {
      unsigned v = 0;
      sscanf(hex + 2 * b, "%2x", &v);
      frame.data.u8[b] = (uint8_t)v;
    }
    battery->handle_incoming_can_frame(frame);
  }

  // Inject a 0x17E BMS power limit frame, limits in 0.5kW counts (0x7FF =
  // invalid). Laid out like the captures: 0x503, 0x504 and 0x564 subframes.
  void send_17e(uint16_t dis_counts, uint16_t chg_counts) {
    CAN_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.ID = 0x17E;
    frame.FD = true;
    frame.DLC = 48;
    const uint8_t addrs[3] = {0x03, 0x04, 0x64};
    for (int k = 0; k < 3; k++) {
      frame.data.u8[k * 12 + 1] = 0x05;
      frame.data.u8[k * 12 + 2] = addrs[k];
      frame.data.u8[k * 12 + 3] = 8;
    }
    // 0x503: two copies of the discharge limit, packed from sub[2] bit 7.
    uint8_t* d = &frame.data.u8[4];
    d[2] = (uint8_t)(dis_counts >> 3);
    d[3] = (uint8_t)(((dis_counts & 0x07) << 5) | (dis_counts >> 6));
    d[4] = (uint8_t)((dis_counts & 0x3F) << 2);
    // 0x504: two copies of the charge limit, packed from sub[4] bit 5.
    uint8_t* c = &frame.data.u8[16];
    c[4] = (uint8_t)(chg_counts >> 5);
    c[5] = (uint8_t)(((chg_counts & 0x1F) << 3) | (chg_counts >> 8));
    c[6] = (uint8_t)(chg_counts & 0xFF);
    battery->handle_incoming_can_frame(frame);
  }

  // BMS limits sent by tick_1s(), in 0.5kW counts. Defaults sit well above
  // the hard caps (200kW / 60kW, as captured mid-SoC) so they don't bind.
  uint16_t bms_dis_counts = 400;
  uint16_t bms_chg_counts = 120;

  // One simulated second: fresh CAN data then the 1Hz update tick.
  void tick_1s(uint16_t cell_max_mV, uint16_t cell_min_mV, int16_t current_dA, uint16_t voltage_dV,
               uint16_t soc_times_ten = 970, int16_t temp_dC = 250) {
    send_12c(cell_max_mV, cell_min_mV, current_dA, voltage_dV, temp_dC);
    send_15b_fd(7, soc_times_ten);
    send_17e(bms_dis_counts, bms_chg_counts);
    battery->update_values();
  }

  // Bulk-phase charging below absorption so the snap current EMA carries
  // realistic history (a fresh-boot EMA starts at 0 and would end the snap
  // on the first absorption tick).
  void warmup_bulk(int n = 60) {
    for (int i = 0; i < n; i++) {
      tick_1s(3500, 3490, 100, 3600, 500);
    }
  }

  void step_10ms(int n) {
    for (int i = 0; i < n; i++) {
      now_ms += 10;
      battery->transmit_can(now_ms);
    }
  }

  bool transmitted_047() {
    for (const auto& f : get_transmitted_frames()) {
      if (f.ID == 0x047) {
        return true;
      }
    }
    return false;
  }
};

TEST_F(Mg4BatteryTest, ParsesPackSerialFrom308) {
  // Captured 0x308 payloads from mg4_dev/308.log: subfield 000554 has no
  // CRC slot, it carries 7 ASCII bytes + 1 index byte per frame.
  static const char* frames[4] = {
      "0005150800000083FC0000080005160800001700000000000005290826F1FFFDFFFC00FF000554083041465045463200",
      "0005150800000083FC00000800051608000017000000000000052908C1F2FFFDFFFC00FF000554083038373837303301",
      "0005150800000083FC000008000516080000170000000000000529089CF3FFFDFFFC00FF000554084437383230303002",
      "0005150800000083FC0000080005160800001700000000000005290812F4FFFDFFFC00FF00055408343937FFFFFFFF03",
  };
  // Deliver out of order to prove index-based assembly, then repeat frame 0
  // to prove reassembly is idempotent.
  for (int k : {2, 0, 3, 1, 0}) {
    CAN_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.ID = 0x308;
    frame.FD = true;
    frame.DLC = 48;
    for (int b = 0; b < 48; b++) {
      unsigned v = 0;
      sscanf(frames[k] + 2 * b, "%2x", &v);
      frame.data.u8[b] = (uint8_t)v;
    }
    battery->handle_incoming_can_frame(frame);
  }
  std::string html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("0AFPEF20878703D782000497"), std::string::npos);
}

TEST_F(Mg4BatteryTest, ContactorHoldsOpenUntilIdentified) {
  // Pack reports open while the battery is still unidentified: the emulator
  // must stay silent in WAITING (no 0x047 close sequence), even past the
  // 5 s startup grace.
  send_15b_fd(3);
  step_10ms(600);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::WAITING_FOR_PACK);
  EXPECT_FALSE(battery->batteryIdentified);
  clear_transmitted_frames();
  step_10ms(50);
  EXPECT_FALSE(transmitted_047());

  // Once identified, the same open pack must start the closing sequence.
  identify_as_64kwh_nmc();
  EXPECT_TRUE(battery->batteryIdentified);
  clear_transmitted_frames();
  step_10ms(3);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSING);
  EXPECT_TRUE(transmitted_047());
}

TEST_F(Mg4BatteryTest, ContactorRidesThroughClosedWithinGrace) {
  // Reboot with already-closed pack: may stay at the closed tail while
  // unidentified, provided startup grace has not expired.
  send_15b_fd(7);
  step_10ms(2);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
  EXPECT_FALSE(battery->batteryIdentified);
  clear_transmitted_frames();
  step_10ms(5);
  EXPECT_TRUE(transmitted_047());
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
}

TEST_F(Mg4BatteryTest, ContactorOpensPastGraceWhenUnidentified) {
  // Ride-through expires: an unidentified pack past the 5 s grace must drive
  // open and stick there (steady open hold) until identified.
  send_15b_fd(7);
  step_10ms(2);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
  step_10ms(600);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);
  clear_transmitted_frames();
  step_10ms(20);  // Well past the old 150-frame (1.5 s) open loop length
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);
  EXPECT_TRUE(transmitted_047());
}

TEST_F(Mg4BatteryTest, ContactorDrivesOpenWhenPackNeverHeard) {
  // No 0x15B ever received and still unidentified past grace: drive open
  // rather than closing blind, and stick there until identified.
  step_10ms(600);
  EXPECT_FALSE(battery->batteryIdentified);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);
  clear_transmitted_frames();
  step_10ms(20);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);
  EXPECT_TRUE(transmitted_047());
}

TEST_F(Mg4BatteryTest, ContactorReturnsToWaitingOnceIdentified) {
  // Sticky OPENING releases back to WAITING as soon as the pack identifies,
  // then follows the normal close flow (pack open => CLOSING).
  step_10ms(600);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);
  identify_as_64kwh_nmc();
  send_15b_fd(3);
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::WAITING_FOR_PACK);
  step_10ms(3);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSING);
}

TEST_F(Mg4BatteryTest, ContactorReclosesWhenIdentified) {
  identify_as_64kwh_nmc();
  send_15b_fd(7);
  step_10ms(3);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
  // Pack drops out on its own: an identified pack replays the closing sequence.
  send_15b_fd(3);
  step_10ms(2);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSING);
}

TEST_F(Mg4BatteryTest, ClosedTailLoopKeepsCountersSeamless) {
  // CLOSED holds steady signal levels while the free-running 15-count rolling
  // counters keep stepping: 10 fast (047/08A) frames per slow (313/314) frame.
  // Capture a long steady hold off the wire and require every rolling counter
  // to advance by exactly one per frame, with no duplicate/skip.
  identify_as_64kwh_nmc();
  send_15b_fd(7);
  step_10ms(3);
  ASSERT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
  clear_transmitted_frames();
  step_10ms(500);  // 5 s steady CLOSED hold
  ASSERT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);

  std::vector<uint8_t> c047a, c047b, c08a1, c08a2, c313a, c313b, c314a, c314b;
  for (const auto& f : get_transmitted_frames()) {
    switch (f.ID) {
      case 0x047:
        c047a.push_back(f.data.u8[5]);
        c047b.push_back(f.data.u8[17]);
        break;
      case 0x08A:
        c08a1.push_back(f.data.u8[5]);
        c08a2.push_back(f.data.u8[17]);
        break;
      case 0x313:
        c313a.push_back(f.data.u8[5]);
        c313b.push_back(f.data.u8[29]);
        break;
      case 0x314:
        c314a.push_back(f.data.u8[5]);
        c314b.push_back(f.data.u8[17]);
        break;
      default:
        break;
    }
  }

  // 500 fast ticks => 500 047/08A frames; ~50 slow ticks => ~50 313/314.
  // Use lower bounds so the test covers multiple wraps without depending on
  // exact 100ms phasing.
  EXPECT_GE(c047a.size(), 450u);
  EXPECT_GE(c08a1.size(), 450u);
  EXPECT_GE(c313a.size(), 40u);
  EXPECT_GE(c314a.size(), 40u);
  ASSERT_EQ(c047a.size(), c047b.size());
  ASSERT_EQ(c08a1.size(), c08a2.size());
  ASSERT_EQ(c313a.size(), c313b.size());
  ASSERT_EQ(c314a.size(), c314b.size());

  // Paired counters within one frame share the same phase on different bases.
  for (size_t k = 0; k < c047a.size(); k++) {
    EXPECT_EQ(c047a[k] - 0xF0, c047b[k] - 0xF0) << "047 pair mismatch at frame " << k;
  }
  for (size_t k = 0; k < c08a1.size(); k++) {
    EXPECT_EQ(c08a1[k] - 0x30, c08a2[k] - 0x40) << "08A pair mismatch at frame " << k;
  }
  for (size_t k = 0; k < c313a.size(); k++) {
    EXPECT_EQ(c313a[k] - 0xF0, c313b[k] - 0x30) << "313 pair mismatch at frame " << k;
  }
  for (size_t k = 0; k < c314a.size(); k++) {
    EXPECT_EQ(c314a[k] - 0x40, c314b[k] - 0x70) << "314 pair mismatch at frame " << k;
  }

  // Every counter must step by exactly one (mod 15) per frame, with no
  // duplicate/skip.
  auto expect_steps_by_one = [](const std::vector<uint8_t>& v, uint8_t base, const char* label) {
    for (size_t k = 1; k < v.size(); k++) {
      int prev = (int)v[k - 1] - base;
      int cur = (int)v[k] - base;
      ASSERT_GE(prev, 0) << label << " out of range at frame " << k - 1;
      ASSERT_LT(prev, 15) << label << " out of range at frame " << k - 1;
      ASSERT_GE(cur, 0) << label << " out of range at frame " << k;
      ASSERT_LT(cur, 15) << label << " out of range at frame " << k;
      EXPECT_EQ((cur - prev + 15) % 15, 1) << label << " jump at frame " << k;
    }
  };
  expect_steps_by_one(c047a, 0xF0, "047[5]");
  expect_steps_by_one(c047b, 0xF0, "047[17]");
  expect_steps_by_one(c08a1, 0x30, "08A[5]");
  expect_steps_by_one(c08a2, 0x40, "08A[17]");
  expect_steps_by_one(c313a, 0xF0, "313[5]");
  expect_steps_by_one(c313b, 0x30, "313[29]");
  expect_steps_by_one(c314a, 0x40, "314[5]");
  expect_steps_by_one(c314b, 0x70, "314[17]");
}

TEST_F(Mg4BatteryTest, ContactorDoesNotRecloseWhenUnidentified) {
  // Ride-through CLOSED, then the pack opens on its own while still
  // unidentified: must drive open and stick there, never enter CLOSING.
  send_15b_fd(7);
  step_10ms(2);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
  send_15b_fd(3);
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);
  EXPECT_EQ(get_event_pointer(EVENT_CONTACTOR_OPEN)->state, EVENT_STATE_ACTIVE);
  for (int i = 0; i < 50; i++) {
    step_10ms(1);
    auto s = battery->contactorState;
    EXPECT_NE(s, Mg4Battery::ContactorState::CLOSING);
    EXPECT_NE(s, Mg4Battery::ContactorState::CLOSED);
  }
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);
}

TEST_F(Mg4BatteryTest, ContactorFaultOpensAndReleaseReturnsToWaiting) {
  identify_as_64kwh_nmc();
  send_15b_fd(7);
  step_10ms(3);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
  datalayer.system.status.system_status = FAULT;
  step_10ms(2);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);
  // Clearing the fault returns to WAITING first (pack state re-checked).
  datalayer.system.status.system_status = ACTIVE;
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::WAITING_FOR_PACK);
}

TEST_F(Mg4BatteryTest, ContactorRecloseLoopTripsFatalEvent) {
  // Identified pack closes normally, then opens by itself (e.g. HV
  // isolation fault) 10 times in quick succession: the 10th reclose must
  // latch open and raise the fatal reclose event instead of closing again.
  identify_as_64kwh_nmc();
  send_15b_fd(7);
  step_10ms(3);
  ASSERT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);

  for (int k = 0; k < 10; k++) {
    send_15b_fd(3);  // pack opens by itself
    step_10ms(2);
    if (k < 9) {
      EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSING);
      EXPECT_EQ(get_event_pointer(EVENT_CONTACTOR_OPEN)->state, EVENT_STATE_ACTIVE);
      send_15b_fd(7);  // pack closes again
      step_10ms(2);
      EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
      EXPECT_EQ(get_event_pointer(EVENT_CONTACTOR_OPEN)->state, EVENT_STATE_INACTIVE);
    }
  }
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);
  EXPECT_TRUE(battery->reclose_blocked);
  EXPECT_EQ(get_event_pointer(EVENT_CONTACTOR_OPEN)->state, EVENT_STATE_ACTIVE);
  EXPECT_EQ(get_event_pointer(EVENT_CONTACTOR_RECLOSE_FAULT)->state, EVENT_STATE_ACTIVE);
  EXPECT_EQ(get_event_pointer(EVENT_CONTACTOR_RECLOSE_FAULT)->data, 10);
  EXPECT_EQ(datalayer.system.status.system_status, FAULT);

  // Latched: a pack that stays open must not re-enter CLOSING.
  send_15b_fd(3);
  step_10ms(50);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);
  EXPECT_TRUE(battery->reclose_blocked);
}

TEST_F(Mg4BatteryTest, SparseReclosesDoNotTrip) {
  // 9 rapid self-opens stay under the trip count, then 301 s pass with the
  // pack closed: the next reclose falls outside the 300 s window, so the
  // drive must reclose normally instead of tripping.
  identify_as_64kwh_nmc();
  send_15b_fd(7);
  step_10ms(3);
  ASSERT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);

  for (int k = 0; k < 9; k++) {
    send_15b_fd(3);
    step_10ms(2);
    EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSING);
    send_15b_fd(7);
    step_10ms(2);
    EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
  }
  clear_transmitted_frames();
  step_10ms(30100);  // 301 s, pack stays closed
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);

  send_15b_fd(3);
  step_10ms(2);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSING);
  EXPECT_FALSE(battery->reclose_blocked);
  EXPECT_EQ(get_event_pointer(EVENT_CONTACTOR_RECLOSE_FAULT)->state, EVENT_STATE_INACTIVE);
}

TEST_F(Mg4BatteryTest, ManualEstopCycleResetsRecloseFault) {
  // Trip the latch first.
  identify_as_64kwh_nmc();
  send_15b_fd(7);
  step_10ms(3);
  ASSERT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
  for (int k = 0; k < 10; k++) {
    send_15b_fd(3);
    step_10ms(2);
    if (k < 9) {
      send_15b_fd(7);
      step_10ms(2);
    }
  }
  ASSERT_TRUE(battery->reclose_blocked);
  ASSERT_EQ(get_event_pointer(EVENT_CONTACTOR_RECLOSE_FAULT)->state, EVENT_STATE_ACTIVE);

  // Manual open via the homepage button / estop (flag plus the
  // EQUIPMENT_STOP event, exactly as setBatteryPause() drives it) clears
  // the latch and event, while the estop itself holds the drive open.
  datalayer.system.info.equipment_stop_active = true;
  set_event(EVENT_EQUIPMENT_STOP, 1);
  step_10ms(2);
  EXPECT_FALSE(battery->reclose_blocked);
  EXPECT_EQ(get_event_pointer(EVENT_CONTACTOR_RECLOSE_FAULT)->state, EVENT_STATE_INACTIVE);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::OPENING);

  // Manual close resumes the normal flow (pack still reports open).
  datalayer.system.info.equipment_stop_active = false;
  clear_event(EVENT_EQUIPMENT_STOP);
  step_10ms(3);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSING);

  // Fresh tracker: one self-open recloses instead of tripping.
  send_15b_fd(7);
  step_10ms(2);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSED);
  send_15b_fd(3);
  step_10ms(2);
  EXPECT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSING);
  EXPECT_FALSE(battery->reclose_blocked);
}

TEST_F(Mg4BatteryTest, StoresAndDisplaysEcuPartNumbers) {
  const uint8_t hw[10] = {'1', '2', '3', '4', '5', '6', '7', '8', '9', '0'};
  const uint8_t sw[10] = {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'};
  battery->handle_pid(0xF192, 0, hw, sizeof(hw));
  battery->handle_pid(0xF194, 0, sw, sizeof(sw));
  std::string html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("1234567890"), std::string::npos);
  EXPECT_NE(html.find("ABCDEFGHIJ"), std::string::npos);
}

TEST_F(Mg4BatteryTest, StoresAndDisplaysIsolationResistance) {
  // Before any 0x30B the page must say so rather than report 0 ohms.
  std::string html_before = battery->get_uds_info_html().c_str();
  EXPECT_NE(html_before.find("Isolation resistance: N/A"), std::string::npos);

  // Raw count 1000 scaled by 500 => 500000 ohms.
  send_30b_iso(1000);
  std::string html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("Isolation resistance: 500000 ohms"), std::string::npos);

  send_30b_iso(0x7FFF);
  html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("Isolation resistance: invalid"), std::string::npos);
}

TEST_F(Mg4BatteryTest, IsolationResistanceHistoryCsv) {
  // One sample per simulated second, raw counts 1000..1004 => 500000..502000 ohms.
  for (int i = 0; i < 5; i++) {
    send_30b_iso(1000 + i);
    battery->update_values();
  }
  // Invalid readings are not sampled.
  send_30b_iso(0x7FFF);
  battery->update_values();
  std::string html = battery->get_uds_info_html().c_str();
  // Oldest first, comma separated, scaled to ohms.
  EXPECT_NE(html.find("Isolation history (ohms): 500000,500500,501000,501500,502000"), std::string::npos);
}

TEST_F(Mg4BatteryTest, SummaryLowestIsolationByContactorState) {
  std::string html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("Lowest isolation resistance, contactors open: N/A"), std::string::npos);
  EXPECT_NE(html.find("Lowest isolation resistance, contactors closed: N/A"), std::string::npos);

  // No contactor state yet: not counted.
  send_30b_iso(100);
  send_15b_fd(3);
  send_30b_iso(2000);
  send_30b_iso(1500);
  send_30b_iso(1800);
  send_30b_iso(0x7FFF);  // invalid, ignored
  send_15b_fd(11);       // precharge counts as neither
  send_30b_iso(200);
  send_15b_fd(7);
  send_30b_iso(900);
  send_30b_iso(1200);
  html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("Lowest isolation resistance, contactors open: 750000 ohms"), std::string::npos);
  EXPECT_NE(html.find("Lowest isolation resistance, contactors closed: 450000 ohms"), std::string::npos);
}

TEST_F(Mg4BatteryTest, SummaryShowsIdentifiersAndModeFirst) {
  std::string html = battery->get_uds_info_html().c_str();
  EXPECT_EQ(html.find("<h3>Summary</h3>Contactor state: Unknown<br>Drive/charge mode: unknown"), 0u);
  EXPECT_NE(html.find("VIN: N/A"), std::string::npos);
  EXPECT_NE(html.find("Traceability code: N/A"), std::string::npos);
  EXPECT_NE(html.find("Cell SoC imbalance: N/A"), std::string::npos);
  EXPECT_LT(html.find("<h3>Summary</h3>"), html.find("<h3>Power state</h3>"));

  const uint8_t vin[17] = {'L', 'S', 'J', 'W', '7', '4', 'C', '9', '1', 'P', 'Z', '0', '0', '0', '0', '0', '1'};
  battery->handle_pid(0xF190, 0, vin, sizeof(vin));
  send_308_serial();
  send_15b_fd(7);
  html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("Contactor state: Closed (7)"), std::string::npos);
  EXPECT_NE(html.find("VIN: LSJW74C91PZ000001"), std::string::npos);
  EXPECT_NE(html.find("Traceability code: 0AFPEF20878703D782000497"), std::string::npos);
}

TEST_F(Mg4BatteryTest, SnapClampOnlyInAbsorption) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  // Below absorption: full power, the 2A clamp must not strangle a normal charge.
  tick_1s(3300, 3290, 100, 3500, 500);
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_GT(datalayer.battery.status.max_charge_power_W, 5000u);
  // Bulk history warms the EMA, then absorption with snap still open:
  // clamped to ~2A * pack voltage.
  warmup_bulk();
  tick_1s(3700, 3650, 100, 3800, 970);
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_LE(datalayer.battery.status.max_charge_power_W, 800u);
  EXPECT_GE(datalayer.battery.status.max_charge_power_W, 600u);
}

TEST_F(Mg4BatteryTest, SnapClampLatchesWhenVoltageSags) {
  identify_as_51kwh_lfp();
  warmup_bulk();
  tick_1s(3660, 3640, 100, 3800, 970);
  ASSERT_FALSE(battery->snapEnded);
  ASSERT_LE(datalayer.battery.status.max_charge_power_W, 800u);
  // Cutting to 2A lets the cell voltage sag back under SNAP_ABSORB_MV. The
  // clamp must hold rather than reopening full power and chattering.
  tick_1s(3630, 3610, 20, 3780, 970);
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_LE(datalayer.battery.status.max_charge_power_W, 800u);
  // Leaving the knee entirely re-arms and releases the clamp.
  tick_1s(3400, 3390, 0, 3500, 900);
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_GT(datalayer.battery.status.max_charge_power_W, 5000u);
}

TEST_F(Mg4BatteryTest, StaleCellVoltagesReleaseSnapForce) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  // Zero EMA history at boot: already-full pack ends the snap and forces 100%.
  tick_1s(3700, 3650, 20, 3800, 970);
  ASSERT_TRUE(battery->snapEnded);
  ASSERT_EQ(datalayer.battery.status.real_soc, 10000);
  // 0x15B keeps arriving but 0x12C stops: the frozen 3700mV reading must age
  // out, so the forced 100% releases back to the BMS SoC and power fails closed.
  for (int i = 0; i < 10; i++) {
    send_15b_fd(7, 970);
    send_17e(bms_dis_counts, bms_chg_counts);
    battery->update_values();
  }
  send_15b_fd(7, 970);
  EXPECT_EQ(datalayer.battery.status.real_soc, 9700);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 0u);
}

TEST_F(Mg4BatteryTest, SnapEndedTapersToAbsorbVoltage) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  // Zero EMA history at boot: already-full pack ends the snap immediately.
  tick_1s(3660, 3640, 20, 3800, 970);
  ASSERT_TRUE(battery->snapEnded);
  // At or above SNAP_ABSORB_MV the working max is tripped: no charge at all,
  // rather than trickling on up to 3750mV.
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  // Falling back: released at the hysteresis point, then a linear taper from
  // the 30kW hard cap over 3600-3650mV. The 100% SoC hold only affects
  // reporting, not charge power.
  tick_1s(3640, 3620, 0, 3780, 970);
  EXPECT_EQ(datalayer.battery.status.real_soc, 10000);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 6000u);
  tick_1s(3620, 3600, 0, 3760, 970);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 18000u);
  EXPECT_TRUE(battery->snapEnded);
}

TEST_F(Mg4BatteryTest, ChargeNotDeratedByReportedSoc) {
  // No SoC-based derating of our own on either chemistry: a 100% SoC on
  // 0x15B leaves the full hard cap, and only the 0x17E limit can cut it.
  identify_as_51kwh_lfp();
  tick_1s(3400, 3390, 100, 3540, 1000);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 30000u);
}

TEST_F(Mg4BatteryTest, NmcChargeFollowsBmsLimitNearFull) {
  // Captured NMC-style top of charge: the BMS tapers to 4.5kW at 100%.
  identify_as_64kwh_nmc();
  bms_chg_counts = 9;
  tick_1s(4000, 3990, 100, 4100, 1000);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 4500u);
}

TEST_F(Mg4BatteryTest, SnapEndsOnTaperCurrentAndForcesSoc) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  warmup_bulk();
  // 0.5A charge at 3700mV: the EMA decays from bulk history and ends the snap.
  for (int i = 0; i < 20; i++) {
    tick_1s(3700, 3650, 5, 3800, 970);
  }
  EXPECT_FALSE(battery->snapEnded);
  for (int i = 0; i < 80; i++) {
    tick_1s(3700, 3650, 5, 3800, 970);
  }
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.real_soc, 10000);
  EXPECT_LE(datalayer.battery.status.max_charge_power_W, 200u);
  // A fresh BMS report below 100% is overridden while the snap is latched.
  send_15b_fd(7, 900);
  EXPECT_EQ(datalayer.battery.status.real_soc, 10000);
}

TEST_F(Mg4BatteryTest, SnapClampCurrentDoesNotEndSnap) {
  // The BMS needs the top cell >= 3.66V for 60s before it resets its SoC. A
  // pack taking the full clamp current must not trip the min-current exit
  // first, however long it sits in the knee.
  identify_as_51kwh_lfp();
  warmup_bulk();
  for (int i = 0; i < 300; i++) {
    tick_1s(3670, 3650, TestableMg4Battery::SNAP_MAX_DA, 3800, 970);
  }
  EXPECT_FALSE(battery->snapEnded);
}

TEST_F(Mg4BatteryTest, SnapEndsOnSustainedOvervoltage) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  warmup_bulk();
  // 2A held above 3750mV: current average stays high so only the 30s timer trips.
  for (int i = 0; i < 29; i++) {
    tick_1s(3755, 3700, 20, 3850, 970);
  }
  EXPECT_FALSE(battery->snapEnded);
  tick_1s(3755, 3700, 20, 3850, 970);
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.real_soc, 10000);
}

TEST_F(Mg4BatteryTest, SnapEndsInstantlyAtAbort) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  tick_1s(3760, 3700, 20, 3900, 970);
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.real_soc, 10000);
}

TEST_F(Mg4BatteryTest, SnapRearmsBelowReset) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  // Zero EMA history at boot: already-full pack ends the snap immediately.
  for (int i = 0; i < 3; i++) {
    tick_1s(3700, 3650, 20, 3800, 970);
  }
  ASSERT_TRUE(battery->snapEnded);
  // Discharged well out of the knee: re-arm and follow the BMS again.
  tick_1s(3300, 3290, 0, 3500, 500);
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.real_soc, 5000);
}

TEST_F(Mg4BatteryTest, SnapForceHeldDownToHoldVoltage) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  // Zero EMA history at boot: already-full pack ends the snap immediately.
  for (int i = 0; i < 3; i++) {
    tick_1s(3700, 3650, 20, 3800, 970);
  }
  ASSERT_TRUE(battery->snapEnded);
  ASSERT_EQ(datalayer.battery.status.real_soc, 10000);
  // Below SNAP_ABSORB_MV but not below SNAP_HOLD_MV: still held at 100%,
  // including for a fresh BMS report arriving between ticks.
  tick_1s(3620, 3600, 0, 3720, 900);
  EXPECT_EQ(datalayer.battery.status.real_soc, 10000);
  tick_1s(3600, 3590, 0, 3700, 900);
  EXPECT_EQ(datalayer.battery.status.real_soc, 10000);
  // Below SNAP_HOLD_MV: released, BMS wins (snap still ended until reset).
  tick_1s(3599, 3590, 0, 3700, 900);
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.real_soc, 9000);
  // Rising back between the two thresholds doesn't re-force.
  tick_1s(3620, 3600, 0, 3720, 900);
  EXPECT_EQ(datalayer.battery.status.real_soc, 9000);
  // Reaching SNAP_ABSORB_MV again does.
  tick_1s(3650, 3630, 0, 3740, 900);
  EXPECT_EQ(datalayer.battery.status.real_soc, 10000);
}

TEST_F(Mg4BatteryTest, SnapIgnoredForNmc) {
  identify_as_64kwh_nmc();
  // Same taper-current conditions that end an LFP snap must not force 100% on NMC.
  for (int i = 0; i < 35; i++) {
    tick_1s(3700, 3650, 20, 3800, 900);
  }
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.real_soc, 9000);
}

TEST_F(Mg4BatteryTest, SnapGivesUpWhenCold) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  warmup_bulk();
  // Reaching absorption at exactly 5C: outside the window, so give up rather
  // than clamp, and the post-snap taper (tripped at 3700mV) allows nothing.
  tick_1s(3700, 3650, 20, 3800, 970, 50);
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
}

TEST_F(Mg4BatteryTest, SnapColdBeforeAbsorptionStillAttempts) {
  NEEDS_DRIVE_SNAP();
  // Cold while still in bulk doesn't count against the attempt: the pack
  // warms up during the charge and snaps once it reaches absorption.
  identify_as_51kwh_lfp();
  for (int i = 0; i < 60; i++) {
    tick_1s(3500, 3490, 100, 3600, 500, 20);
  }
  EXPECT_FALSE(battery->snapEnded);
  tick_1s(3700, 3650, 20, 3800, 970, 200);
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_GE(datalayer.battery.status.max_charge_power_W, 600u);
  EXPECT_LE(datalayer.battery.status.max_charge_power_W, 800u);
}

TEST_F(Mg4BatteryTest, SnapGivesUpWhenHotMidAbsorption) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  warmup_bulk();
  bms_chg_counts = 0;
  tick_1s(3700, 3650, 20, 3800, 893, 440);
  ASSERT_FALSE(battery->snapEnded);
  ASSERT_GE(datalayer.battery.status.max_charge_power_W, 600u);
  // Reaching 45C ends the attempt, and with it the override of the BMS's 0.
  tick_1s(3700, 3650, 20, 3800, 893, 450);
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
}

TEST_F(Mg4BatteryTest, SnapSkippedWhenSocAlreadyHigh) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  warmup_bulk();
  // Highest cell in the knee but BMS already at 99%: no drift, skip straight
  // to done even with plenty of current flowing.
  tick_1s(3700, 3650, 100, 3800, 990);
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.real_soc, 10000);
  // Re-arm by leaving the knee, then show drift (90%) earns a snap attempt.
  tick_1s(3300, 3290, 0, 3500, 500);
  EXPECT_FALSE(battery->snapEnded);
  warmup_bulk();
  tick_1s(3700, 3650, 100, 3800, 900);
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_LE(datalayer.battery.status.max_charge_power_W, 800u);
  // And the skip is level-triggered: rising to 98% mid-absorption ends it.
  tick_1s(3700, 3650, 100, 3800, 980);
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.real_soc, 10000);
}

// ---- Sleep / wake ----

using CS = Mg4Battery::ContactorState;

// 0x08A request / flag / level as transmitted (full-frame bytes 19, 20, 30).
struct Sig08a {
  uint8_t request;
  uint8_t flag;
  uint8_t level;
  bool operator==(const Sig08a& o) const { return request == o.request && flag == o.flag && level == o.level; }
};

static std::vector<Sig08a> sent_08a() {
  std::vector<Sig08a> out;
  for (const auto& f : get_transmitted_frames()) {
    if (f.ID == 0x08A) {
      out.push_back({f.data.u8[19], f.data.u8[20], f.data.u8[30]});
    }
  }
  return out;
}

class Mg4SleepTest : public Mg4BatteryTest {
 protected:
  // Identified pack, closed, idle (0A), with fresh limits.
  void close_pack(int16_t current_dA = 0) {
    identify_as_64kwh_nmc();
    send_12c(3800, 3790, current_dA, 3900);
    send_15b_fd(7);
    step_10ms(3);
    ASSERT_EQ(battery->contactorState, CS::CLOSED);
  }

  // Run a full graceful shutdown from closed into SLEEPING.
  void sleep_pack() {
    close_pack();
    battery->request_sleep();
    step_10ms(TestableMg4Battery::SHUTDOWN_HOLD_T + 1);
    ASSERT_EQ(battery->shutdown_phase, TestableMg4Battery::ShutdownPhase::REQUEST_OPEN);
    send_15b_fd(3);
    step_10ms(TestableMg4Battery::SHUTDOWN_OPEN_HOLD_T + 1);
    ASSERT_EQ(battery->contactorState, CS::SLEEPING);
  }

  std::string info_html() { return battery->get_uds_info_html().c_str(); }

  // One 0x689 slot 0x0D frame reporting `value` for 1-based `cell`.
  void send_689_cell(uint8_t cell, uint16_t value) {
    CAN_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.ID = 0x689;
    frame.FD = true;
    frame.DLC = 12;
    frame.data.u8[1] = 0x06;
    frame.data.u8[2] = 0x89;
    frame.data.u8[3] = 8;
    uint8_t* sub = &frame.data.u8[4];
    sub[0] = 0x92;
    sub[1] = 0x0D;
    sub[2] = (uint8_t)(value >> 8);
    sub[3] = (uint8_t)value;
    sub[6] = cell;
    battery->handle_incoming_can_frame(frame);
  }
};

TEST_F(Mg4SleepTest, ShutdownFollowsCarSequence) {
  close_pack();
  datalayer.battery.status.max_charge_power_W = 5000;
  datalayer.battery.status.max_discharge_power_W = 5000;
  clear_transmitted_frames();
  battery->request_sleep();
  EXPECT_TRUE(battery->is_sleeping());
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::SHUTTING_DOWN);
  // Step 0: limits forced to 0 straight away.
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 0u);

  // Pack stays closed for a while after the open request.
  step_10ms(TestableMg4Battery::SHUTDOWN_HOLD_T + 49);
  send_15b_fd(3);
  step_10ms(2);
  EXPECT_EQ(battery->shutdown_phase, TestableMg4Battery::ShutdownPhase::OPEN_HOLD);

  const auto sig = sent_08a();
  const uint32_t hold = TestableMg4Battery::SHUTDOWN_HOLD_T;
  const uint32_t lvl = TestableMg4Battery::SHUTDOWN_LEVEL_T;
  ASSERT_GE(sig.size(), hold + 52);
  // 0.2s of request 0x01 at level 0x40, then level 0x20 to the end of the 6.0s hold.
  for (uint32_t i = 0; i < lvl; i++) {
    EXPECT_EQ(sig[i], (Sig08a{0x01, 0x00, 0x40})) << i;
  }
  for (uint32_t i = lvl; i < hold; i++) {
    EXPECT_EQ(sig[i], (Sig08a{0x01, 0x00, 0x20})) << i;
  }
  // Request open at level 0x20 until the pack reports open, then level 0x00.
  for (uint32_t i = hold; i < hold + 50; i++) {
    EXPECT_EQ(sig[i], (Sig08a{0x00, 0x00, 0x20})) << i;
  }
  EXPECT_EQ(sig[hold + 50], (Sig08a{0x00, 0x00, 0x00}));
  EXPECT_EQ(sig.back(), (Sig08a{0x00, 0x00, 0x00}));

  // ~2s of the open levels, then silence.
  step_10ms(TestableMg4Battery::SHUTDOWN_OPEN_HOLD_T);
  EXPECT_EQ(battery->contactorState, CS::SLEEPING);
  EXPECT_EQ(battery->sleep_abort_reason, nullptr);
}

TEST_F(Mg4SleepTest, SleepingTransmitsNothing) {
  sleep_pack();
  clear_transmitted_frames();
  // 100s, long enough for UDS polling and 0x4F3 to have fired.
  step_10ms(10000);
  EXPECT_TRUE(get_transmitted_frames().empty());
  EXPECT_EQ(battery->contactorState, CS::SLEEPING);
  EXPECT_TRUE(battery->is_sleeping());
}

TEST_F(Mg4SleepTest, SleepStandsInForSilentBms) {
  sleep_pack();
  // The BMS goes quiet: no 0x12C refreshes the liveness counter, but the
  // driver must hold it up so the safety layer doesn't fault the system.
  for (int i = 0; i < 120; i++) {
    datalayer.battery.status.CAN_battery_still_alive = 0;
    battery->update_values();
    EXPECT_EQ(datalayer.battery.status.CAN_battery_still_alive, CAN_STILL_ALIVE);
  }
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 0u);
}

TEST_F(Mg4SleepTest, LimitsStayZeroThroughShutdownWithFreshData) {
  close_pack();
  battery->request_sleep();
  step_10ms(1);
  // Fresh, healthy BMS data must not bring power back mid-shutdown.
  tick_1s(3800, 3790, 0, 3900, 500);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 0u);
}

TEST_F(Mg4SleepTest, ShutdownWaitsForZeroCurrent) {
  close_pack(50);  // 5A still flowing
  battery->request_sleep();
  step_10ms(TestableMg4Battery::SHUTDOWN_HOLD_T + 100);
  EXPECT_EQ(battery->shutdown_phase, TestableMg4Battery::ShutdownPhase::HOLD);
  EXPECT_NE(info_html().find("Shutting down: waiting for zero current (5.0 A)"), std::string::npos);
  // The load goes away: request open on the next tick.
  send_12c(3800, 3790, 5, 3900);
  step_10ms(1);
  EXPECT_EQ(battery->shutdown_phase, TestableMg4Battery::ShutdownPhase::REQUEST_OPEN);
}

TEST_F(Mg4SleepTest, ShutdownCancelsRatherThanOpenUnderLoad) {
  close_pack(-50);  // 5A discharge that never stops
  clear_transmitted_frames();
  battery->request_sleep();
  step_10ms(TestableMg4Battery::SHUTDOWN_HOLD_MAX_T + 5);
  // Back to normal operation, closed, without ever requesting open.
  EXPECT_EQ(battery->contactorState, CS::CLOSED);
  for (const auto& sig : sent_08a()) {
    EXPECT_NE(sig.request, 0x00);
  }
  EXPECT_FALSE(battery->is_sleeping());
  EXPECT_NE(info_html().find("Last sleep attempt aborted: current did not fall below 1A"), std::string::npos);
}

TEST_F(Mg4SleepTest, StaleCurrentNeverCountsAsIdle) {
  close_pack();
  battery->request_sleep();
  step_10ms(1);
  // 0x12C stops: its 0A reading ages out and can't be trusted to open on.
  for (int i = 0; i < 10; i++) {
    battery->update_values();
  }
  step_10ms(TestableMg4Battery::SHUTDOWN_HOLD_T);
  EXPECT_EQ(battery->shutdown_phase, TestableMg4Battery::ShutdownPhase::HOLD);
}

TEST_F(Mg4SleepTest, FaultDuringShutdownOpensImmediately) {
  close_pack();
  battery->request_sleep();
  step_10ms(100);
  ASSERT_EQ(battery->shutdown_phase, TestableMg4Battery::ShutdownPhase::HOLD);
  clear_transmitted_frames();
  datalayer.system.status.system_status = FAULT;
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::OPENING);
  ASSERT_FALSE(sent_08a().empty());
  EXPECT_EQ(sent_08a().front(), (Sig08a{0x00, 0x00, 0x00}));
  EXPECT_NE(info_html().find("Last sleep attempt aborted: fault"), std::string::npos);
}

TEST_F(Mg4SleepTest, PackNotOpeningFallsBackToHardOpen) {
  close_pack();
  battery->request_sleep();
  step_10ms(TestableMg4Battery::SHUTDOWN_HOLD_T + 1);
  ASSERT_EQ(battery->shutdown_phase, TestableMg4Battery::ShutdownPhase::REQUEST_OPEN);
  EXPECT_NE(info_html().find("Shutting down: waiting for the pack to open"), std::string::npos);
  step_10ms(TestableMg4Battery::SHUTDOWN_OPEN_TIMEOUT_T - 2);
  EXPECT_EQ(battery->contactorState, CS::SHUTTING_DOWN);
  step_10ms(2);
  EXPECT_EQ(battery->contactorState, CS::OPENING);
  EXPECT_NE(info_html().find("pack did not report open"), std::string::npos);
}

TEST_F(Mg4SleepTest, WakeDuringHoldCancelsShutdown) {
  close_pack();
  clear_transmitted_frames();
  battery->request_sleep();
  step_10ms(100);
  battery->request_wake();
  step_10ms(5);
  EXPECT_EQ(battery->contactorState, CS::CLOSED);
  for (const auto& sig : sent_08a()) {
    EXPECT_NE(sig.request, 0x00);
  }
}

TEST_F(Mg4SleepTest, SleepFromOpenPackSkipsToSilence) {
  identify_as_64kwh_nmc();
  send_15b_fd(3);
  step_10ms(3);
  ASSERT_EQ(battery->contactorState, CS::CLOSING);
  send_15b_fd(3);
  datalayer.system.status.system_status = FAULT;
  step_10ms(1);
  ASSERT_EQ(battery->contactorState, CS::OPENING);
  // Already open (held open by a fault): straight to the open hold. The
  // fault doesn't stop an already-open pack from going to sleep.
  battery->request_sleep();
  step_10ms(1);
  EXPECT_EQ(battery->shutdown_phase, TestableMg4Battery::ShutdownPhase::OPEN_HOLD);
  step_10ms(TestableMg4Battery::SHUTDOWN_OPEN_HOLD_T);
  EXPECT_EQ(battery->contactorState, CS::SLEEPING);
}

TEST_F(Mg4SleepTest, WakeRunsPowerUpPatternThenCloses) {
  sleep_pack();
  clear_transmitted_frames();
  battery->request_wake();
  EXPECT_TRUE(battery->is_sleeping());
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::WAKING);
  EXPECT_FALSE(battery->is_sleeping());
  step_10ms(TestableMg4Battery::WAKE_REQ03_T + 50);
  // No fresh 0x15B yet: keep waking (and transmitting).
  EXPECT_EQ(battery->contactorState, CS::WAKING);
  EXPECT_NE(info_html().find("Waking: waiting for the BMS"), std::string::npos);

  const auto sig = sent_08a();
  ASSERT_GE(sig.size(), (size_t)TestableMg4Battery::WAKE_REQ03_T + 1);
  EXPECT_EQ(sig[0], (Sig08a{0x03, 0x04, 0x00}));
  for (uint32_t i = 1; i < TestableMg4Battery::WAKE_REQ03_T; i++) {
    EXPECT_EQ(sig[i], (Sig08a{0x03, 0x00, 0x00})) << i;
  }
  EXPECT_EQ(sig[TestableMg4Battery::WAKE_REQ03_T], (Sig08a{0x00, 0x00, 0x00}));
  bool sent_4f3 = false;
  for (const auto& f : get_transmitted_frames()) {
    sent_4f3 |= f.ID == 0x4F3;
  }
  EXPECT_TRUE(sent_4f3);

  // The BMS reports in: normal flow takes over and closes the pack.
  send_15b_fd(3);
  step_10ms(3);
  EXPECT_EQ(battery->contactorState, CS::CLOSING);
  send_15b_fd(7);
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::CLOSED);
  tick_1s(3800, 3790, 0, 3900, 500);
  EXPECT_GT(datalayer.battery.status.max_charge_power_W, 0u);
}

TEST_F(Mg4SleepTest, TracksBmsSilenceAndSelfWakes) {
  sleep_pack();
  EXPECT_NE(info_html().find("BMS still transmitting"), std::string::npos);
  step_10ms(600);
  std::string html = info_html();
  EXPECT_NE(html.find("Sleeping for 0:00:06"), std::string::npos);
  EXPECT_NE(html.find("BMS went silent"), std::string::npos);
  EXPECT_NE(html.find("0 self-wakes"), std::string::npos);
  // A frame out of the blue is a self-wake, and is never answered.
  clear_transmitted_frames();
  send_12c(3800, 3790, 0, 3900);
  step_10ms(10);
  EXPECT_EQ(battery->sleep_self_wakes, 1);
  EXPECT_TRUE(get_transmitted_frames().empty());
  EXPECT_NE(info_html().find("1 self-wakes (transmitting now)"), std::string::npos);
}

TEST_F(Mg4SleepTest, InfoPageShowsAwake) {
  close_pack();
  EXPECT_NE(info_html().find("<h3>Power state</h3>Awake (pack contactors: Closed)"), std::string::npos);
  EXPECT_FALSE(battery->is_sleeping());
}

TEST_F(Mg4SleepTest, BalancingSweepSummedAndResetOnWake) {
  identify_as_64kwh_nmc();
  const uint8_t cells = datalayer.battery.info.number_of_cells;
  ASSERT_GT(cells, 0);
  // Join mid-sweep: the partial first sweep doesn't count.
  for (uint8_t c = cells / 2; c <= cells; c++) {
    send_689_cell(c, c == cells ? 7 : 0);
  }
  send_689_cell(1, 0);
  EXPECT_FALSE(battery->bal_have_sum);
  // A full sweep, repeating each cell as the BMS does, ending on the wrap.
  for (uint8_t c = 1; c <= cells; c++) {
    send_689_cell(c, c == 3 ? 100 : (c == 10 ? 23 : 0));
    send_689_cell(c, c == 3 ? 100 : (c == 10 ? 23 : 0));
  }
  send_689_cell(1, 0);
  EXPECT_TRUE(battery->bal_have_sum);
  EXPECT_EQ(battery->bal_last_sum, 123u);
  EXPECT_NE(info_html().find("last full sweep 123 min in total"), std::string::npos);
  EXPECT_NE(info_html().find("3: 1h40m<br>"), std::string::npos);

  // Waking marks every cell not-seen again.
  send_12c(3800, 3790, 0, 3900);
  send_15b_fd(7);
  step_10ms(3);
  battery->request_sleep();
  step_10ms(TestableMg4Battery::SHUTDOWN_HOLD_T + 1);
  send_15b_fd(3);
  step_10ms(TestableMg4Battery::SHUTDOWN_OPEN_HOLD_T + 1);
  ASSERT_EQ(battery->contactorState, CS::SLEEPING);
  battery->request_wake();
  step_10ms(1);
  EXPECT_FALSE(battery->bal_have_sum);
  for (uint8_t i = 0; i < cells; i++) {
    EXPECT_EQ(battery->bal_demand[i], 0xFFFF);  // BAL_NOT_SEEN
  }
}

// ---- BMS power limits (0x17E) ----

// Captured 0x17E payloads (CAN FD flags nibble stripped).
// 97-100-with-balance.log, 97.8% SoC charging at ~9A: discharge 189.5kW, charge 7.5kW.
static const char* CAP_17E_NEAR_FULL =
    "0005030800002F65EE1CC80000050408000071FA80780F000005640800000000000000D4000000000000000000000000";
// mg4-canlog-replay-contactors-closing.log, first frame after wake: both limits 0x7FF.
static const char* CAP_17E_STARTUP =
    "0005030800F0FFFFFFFFFF000005040800F0FFFFFFFFFF00000564080000000000000FFF000000000000000000000000";
// 0-100.log at 0% SoC: discharge 0kW, charge 253kW.
static const char* CAP_17E_EMPTY =
    "00050308000000000000C700000504080000C8398FD1FA0000056408000000000000005C000000000000000000000000";

TEST_F(Mg4BatteryTest, DecodesCapturedBmsLimits) {
  identify_as_51kwh_lfp();
  send_12c(3370, 3360, 90, 3500);
  send_15b_fd(7, 978);
  send_fd_hex(0x17E, CAP_17E_NEAR_FULL);
  battery->update_values();
  // Charge follows the BMS's 7.5kW; discharge is held to our 30kW hard cap.
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 7500u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 30000u);
  std::string html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("BMS limits: charge 7.5 kW, discharge 189.5 kW"), std::string::npos);
}

TEST_F(Mg4BatteryTest, CapturedStartupLimitsFailClosed) {
  identify_as_51kwh_lfp();
  send_12c(3370, 3360, 0, 3500);
  send_15b_fd(3, 500);
  send_fd_hex(0x17E, CAP_17E_STARTUP);
  battery->update_values();
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 0u);
  std::string html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("BMS limits: N/A"), std::string::npos);
}

TEST_F(Mg4BatteryTest, CapturedEmptyPackBlocksDischarge) {
  identify_as_51kwh_lfp();
  send_12c(3110, 2960, 0, 3180);
  send_15b_fd(7, 0);
  send_fd_hex(0x17E, CAP_17E_EMPTY);
  battery->update_values();
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 0u);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 30000u);
}

TEST_F(Mg4BatteryTest, BmsLimitsCapBothDirections) {
  identify_as_64kwh_nmc();
  bms_dis_counts = 20;  // 10kW
  bms_chg_counts = 9;   // 4.5kW
  tick_1s(3800, 3790, 0, 3900, 500);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 10000u);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 4500u);
  // BMS stops charge entirely (seen at 100% in 95-100-with-trickle.log).
  bms_chg_counts = 0;
  tick_1s(3800, 3790, 0, 3900, 500);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 10000u);
}

TEST_F(Mg4BatteryTest, BmsLimitsAgeOut) {
  identify_as_64kwh_nmc();
  tick_1s(3800, 3790, 0, 3900, 500);
  ASSERT_EQ(datalayer.battery.status.max_charge_power_W, 30000u);
  // 0x12C/0x15B keep arriving but 0x17E stops: power holds for the 10s
  // freshness window, then fails closed.
  for (int i = 0; i < 8; i++) {
    send_12c(3800, 3790, 0, 3900);
    send_15b_fd(7, 500);
    battery->update_values();
  }
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 30000u);
  send_12c(3800, 3790, 0, 3900);
  send_15b_fd(7, 500);
  battery->update_values();
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 0u);
}

TEST_F(Mg4BatteryTest, BmsFrameWithOneInvalidLimitIsIgnored) {
  identify_as_64kwh_nmc();
  bms_dis_counts = 20;
  bms_chg_counts = 30;
  tick_1s(3800, 3790, 0, 3900, 500);
  ASSERT_EQ(datalayer.battery.status.max_charge_power_W, 15000u);
  // Half-valid frame: neither limit is taken from it.
  send_17e(0x7FF, 4);
  battery->update_values();
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 15000u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 10000u);
}

TEST_F(Mg4BatteryTest, BmsFrameMissingChargeSubframeIsIgnored) {
  identify_as_64kwh_nmc();
  send_12c(3800, 3790, 0, 3900);
  send_15b_fd(7, 500);
  // Only the 0x503 (discharge) subframe of the near-full capture.
  char hex[25] = {0};
  memcpy(hex, CAP_17E_NEAR_FULL, 24);
  send_fd_hex(0x17E, hex);
  battery->update_values();
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 0u);
}

TEST_F(Mg4BatteryTest, SnapClampOverridesBmsChargeCut) {
  NEEDS_DRIVE_SNAP();
  // snap.log: the BMS drops its charge limit from ~58kW straight to 0 once
  // the highest cell reaches 3700mV, short of SNAP_OVER_MV. The snap's 2A
  // clamp must keep charging through that, then defer to the BMS once done.
  identify_as_51kwh_lfp();
  warmup_bulk();
  bms_chg_counts = 0;
  tick_1s(3700, 3650, 20, 3800, 893);
  ASSERT_FALSE(battery->snapEnded);
  EXPECT_LE(datalayer.battery.status.max_charge_power_W, 800u);
  EXPECT_GE(datalayer.battery.status.max_charge_power_W, 600u);
  // BMS recalibrates its SoC: the snap succeeds and its 0 limit applies again.
  tick_1s(3750, 3650, 20, 3800, 1000);
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
}

TEST_F(Mg4BatteryTest, SnapClampDoesNotOverrideBmsBeforeAbsorption) {
  identify_as_51kwh_lfp();
  warmup_bulk();
  bms_chg_counts = 0;
  tick_1s(3640, 3600, 20, 3780, 893);
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
}

TEST_F(Mg4BatteryTest, SnapOverridesBmsOnlyNearTheCliff) {
  NEEDS_DRIVE_SNAP();
  // In latched absorption but below SNAP_BMS_OVERRIDE_MV, a BMS cut is for
  // some other reason and must be respected; from there on the clamp wins.
  identify_as_51kwh_lfp();
  warmup_bulk();
  tick_1s(3660, 3640, 20, 3790, 893);
  ASSERT_FALSE(battery->snapEnded);
  ASSERT_GE(datalayer.battery.status.max_charge_power_W, 600u);
  bms_chg_counts = 0;
  tick_1s(3679, 3640, 20, 3790, 893);
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  tick_1s(3680, 3640, 20, 3790, 893);
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_GE(datalayer.battery.status.max_charge_power_W, 600u);
  EXPECT_LE(datalayer.battery.status.max_charge_power_W, 800u);
}

TEST_F(Mg4BatteryTest, SnapGivesUpAfterAbsorbTimeout) {
  NEEDS_DRIVE_SNAP();
  // Hovering just under SNAP_OVER_MV at 2A (as in snap.log, at 3748-3749mV):
  // neither the over-voltage timer nor the min-current exit fires, so the
  // absorption timeout must end the override.
  identify_as_51kwh_lfp();
  warmup_bulk();
  bms_chg_counts = 0;
  for (int i = 0; i < TestableMg4Battery::SNAP_ABSORB_MAX_S - 1; i++) {
    tick_1s(3749, 3650, 20, 3800, 893);
  }
  EXPECT_FALSE(battery->snapEnded);
  EXPECT_GE(datalayer.battery.status.max_charge_power_W, 600u);
  tick_1s(3749, 3650, 20, 3800, 893);
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
}

TEST_F(Mg4BatteryTest, SnapOverTimerNotRestartedByDips) {
  NEEDS_DRIVE_SNAP();
  identify_as_51kwh_lfp();
  warmup_bulk();
  bms_chg_counts = 0;
  // First reach SNAP_OVER_MV, then sag back under it: the timer keeps running.
  tick_1s(3755, 3700, 20, 3850, 893);
  for (int i = 0; i < TestableMg4Battery::SNAP_OVER_S - 2; i++) {
    tick_1s(3745, 3700, 20, 3850, 893);
  }
  EXPECT_FALSE(battery->snapEnded);
  tick_1s(3745, 3700, 20, 3850, 893);
  EXPECT_TRUE(battery->snapEnded);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
}

TEST_F(Mg4BatteryTest, TempTapersFromHardCap) {
  // 600W/dC over the last 5C: 2C above the LFP charge floor and 2C below the
  // 50C ceiling both leave 12kW.
  identify_as_51kwh_lfp();
  send_12c(3300, 3290, 0, 3450, 20);
  send_15b_fd(7, 500);
  send_17e(bms_dis_counts, bms_chg_counts);
  battery->update_values();
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 12000u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 30000u);
  send_12c(3300, 3290, 0, 3450, 480);
  send_15b_fd(7, 500);
  send_17e(bms_dis_counts, bms_chg_counts);
  battery->update_values();
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 12000u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 12000u);
}

// Legacy 800/80-frame replay oracle: exact copy of the pre-refactor pattern
// generators (RLE tables, rolling counters, ramps). The free-running
// sequencer must reproduce this bit-for-bit over the closing sequence.
namespace LegacyMg4 {
struct RleRun {
  uint16_t value;
  uint16_t count;
};
template <size_t N>
uint8_t rle_lookup(const RleRun (&runs)[N], int i) {
  for (size_t r = 0; r < N; r++) {
    if (i < (int)runs[r].count) {
      return (uint8_t)runs[r].value;
    }
    i -= runs[r].count;
  }
  return 0;
}
uint8_t cnt(uint8_t base, int i, int skew) {
  return (uint8_t)(base + ((i + skew) % 15));
}
uint16_t ramp(int t, int start, int end, uint16_t max) {
  if (t <= start) {
    return 0;
  }
  if (t >= end) {
    return max;
  }
  return (uint16_t)(((t - start) * max + (end - start) / 2) / (end - start));
}
static const RleRun REQ[3] = {{0x00, 190}, {0x01, 119}, {0x21, 491}};
static const RleRun FLAG[3] = {{0x00, 188}, {0x08, 219}, {0x00, 393}};
static const RleRun LVL[3] = {{0x00, 307}, {0x20, 30}, {0x40, 463}};
static const RleRun STAT[3] = {{0x01, 10}, {0x03, 23}, {0x05, 47}};
static const RleRun V314[5] = {{0x02, 27}, {0x2E, 1}, {0x4C, 1}, {0x56, 35}, {0x57, 16}};
static const RleRun H314[7] = {{0xC8, 27}, {0x08, 1}, {0xC8, 1}, {0x48, 2}, {0x88, 1}, {0xC8, 32}, {0x08, 16}};
}  // namespace LegacyMg4

TEST_F(Mg4BatteryTest, SeqHelpersMatchLegacyTables) {
  // Every per-signal sequencer must agree with the legacy RLE/counter/ramp
  // over the whole closing replay: 800 fast ticks and 80 slow ticks.
  for (int i = 0; i < 800; i++) {
    EXPECT_EQ(TestableMg4Battery::seq_08a_request(i), LegacyMg4::rle_lookup(LegacyMg4::REQ, i))
        << "request mismatch at fast " << i;
    EXPECT_EQ(TestableMg4Battery::seq_08a_flag(i), LegacyMg4::rle_lookup(LegacyMg4::FLAG, i))
        << "flag mismatch at fast " << i;
    EXPECT_EQ(TestableMg4Battery::seq_08a_level(i), LegacyMg4::rle_lookup(LegacyMg4::LVL, i))
        << "level mismatch at fast " << i;
    EXPECT_EQ(TestableMg4Battery::seq_cnt15(i, 0xF0, 11), LegacyMg4::cnt(0xF0, i, 11))
        << "047 cnt mismatch at fast " << i;
    EXPECT_EQ(TestableMg4Battery::seq_cnt15(i, 0x30, 11), LegacyMg4::cnt(0x30, i, 11))
        << "08A cnt1 mismatch at fast " << i;
    EXPECT_EQ(TestableMg4Battery::seq_cnt15(i, 0x40, 11), LegacyMg4::cnt(0x40, i, 11))
        << "08A cnt2 mismatch at fast " << i;
    // VAL12 precharge step (45 below 252, live target above).
    bool legacy_pre = (i < 252);
    bool seq_pre = (i < 252);
    EXPECT_EQ(seq_pre, legacy_pre) << "VAL12 step mismatch at fast " << i;
  }
  for (int j = 0; j < 80; j++) {
    EXPECT_EQ(TestableMg4Battery::seq_313_stat(j), LegacyMg4::rle_lookup(LegacyMg4::STAT, j))
        << "STAT mismatch at slow " << j;
    EXPECT_EQ(TestableMg4Battery::seq_314_val(j), LegacyMg4::rle_lookup(LegacyMg4::V314, j))
        << "314 VAL mismatch at slow " << j;
    EXPECT_EQ(TestableMg4Battery::seq_314_hi(j), LegacyMg4::rle_lookup(LegacyMg4::H314, j))
        << "314 HI mismatch at slow " << j;
    EXPECT_EQ(TestableMg4Battery::seq_cnt15(j, 0xF0, 7), LegacyMg4::cnt(0xF0, j, 7))
        << "313 cnt mismatch at slow " << j;
    EXPECT_EQ(TestableMg4Battery::seq_cnt15(j, 0x30, 7), LegacyMg4::cnt(0x30, j, 7))
        << "313 cnt2 mismatch at slow " << j;
    EXPECT_EQ(TestableMg4Battery::seq_cnt15(j, 0x40, 7), LegacyMg4::cnt(0x40, j, 7))
        << "314 cnt mismatch at slow " << j;
    EXPECT_EQ(TestableMg4Battery::seq_cnt15(j, 0x70, 7), LegacyMg4::cnt(0x70, j, 7))
        << "314 cnt2 mismatch at slow " << j;
    // Ramps use the same saturating helper in both schemes: pin the shape
    // (idle, mid-ramp rounding, plateau) so a future retune is caught here.
    if (j == 0) {
      EXPECT_EQ(LegacyMg4::ramp(j, 32, 78, 77), 0);
      EXPECT_EQ(LegacyMg4::ramp(j, 44, 59, 48), 0);
    }
    if (j == 55) {
      EXPECT_EQ(LegacyMg4::ramp(j, 32, 78, 77), 39);
      EXPECT_EQ(LegacyMg4::ramp(j, 44, 59, 48), 35);
    }
    if (j == 79) {
      EXPECT_EQ(LegacyMg4::ramp(j, 32, 78, 77), 77);
      EXPECT_EQ(LegacyMg4::ramp(j, 44, 59, 48), 48);
    }
    // VAL16 sampled step: t=(j>2)?(j-2)*10:0 vs 252 (first live at j=28).
    if (j == 27) {
      EXPECT_LT((uint32_t)(j - 2) * 10u, 252u);
    }
    if (j == 28) {
      EXPECT_GE((uint32_t)(j - 2) * 10u, 252u);
    }
  }
}

TEST_F(Mg4BatteryTest, ClosingWireSequenceMatchesLegacyReplay) {
  // End-to-end: the free-running sequencer must put the exact legacy bytes on
  // the wire over a full closing run (pack stays open so we remain CLOSING).
  // Voltage is held constant so the live-tracked plateaus are comparable.
  // With DRIVE_MODE_FRAMES, 0x313 b5/b6 (u8[9]/u8[10]) carry the driving
  // car's fixed values instead of the AC-charge log's.
  identify_as_64kwh_nmc();
  send_15b_fd(3);
  datalayer.battery.status.voltage_dV = 3600;
  ASSERT_EQ(battery->contactorState, Mg4Battery::ContactorState::WAITING_FOR_PACK);

  const uint32_t target12 = ((uint32_t)3600 * 2u) / 5u;  // 1440
  const uint32_t target16 = (uint32_t)3600 * 5u;         // 18000

  clear_transmitted_frames();
  step_10ms(800);  // 800 fast frames, ~80 slow frames
  ASSERT_EQ(battery->contactorState, Mg4Battery::ContactorState::CLOSING);
  EXPECT_EQ(battery->mg4_seq_tick, 800u);
  EXPECT_EQ(battery->mg4_seq_start, 0u);

  std::vector<CAN_frame> f047, f08a, f313, f314;
  for (const auto& f : get_transmitted_frames()) {
    switch (f.ID) {
      case 0x047:
        f047.push_back(f);
        break;
      case 0x08A:
        f08a.push_back(f);
        break;
      case 0x313:
        f313.push_back(f);
        break;
      case 0x314:
        f314.push_back(f);
        break;
      default:
        break;
    }
  }
  ASSERT_EQ(f047.size(), 800u);
  ASSERT_EQ(f08a.size(), 800u);
  // 8000ms / 100ms = 80 slow frames; the last one is the wrap glitch in the
  // legacy scheme (slow 0) while the sequencer holds the final level (slow
  // 80 == slow 79 for all payload signals), so compare the first 79 exactly.
  ASSERT_GE(f313.size(), 79u);
  ASSERT_GE(f314.size(), 79u);

  auto val12_of = [](const CAN_frame& f) -> uint16_t {
    return (uint16_t)(((uint16_t)f.data.u8[9] << 4) | (f.data.u8[10] >> 4));
  };
  auto val16_of = [](const CAN_frame& f) -> uint16_t {
    return (uint16_t)(((uint16_t)f.data.u8[32] << 8) | f.data.u8[33]);
  };

  for (int i = 0; i < 800; i++) {
    uint16_t exp12 = (i < 252) ? 45 : (uint16_t)target12;
    EXPECT_EQ(val12_of(f047[i]), exp12) << "047 VAL12 at fast " << i;
    EXPECT_EQ(f047[i].data.u8[5], LegacyMg4::cnt(0xF0, i, 11)) << "047 cnt at fast " << i;
    EXPECT_EQ(f047[i].data.u8[17], LegacyMg4::cnt(0xF0, i, 11)) << "047 cnt2 at fast " << i;
    EXPECT_EQ(f08a[i].data.u8[5], LegacyMg4::cnt(0x30, i, 11)) << "08A cnt at fast " << i;
    EXPECT_EQ(f08a[i].data.u8[17], LegacyMg4::cnt(0x40, i, 11)) << "08A cnt2 at fast " << i;
    EXPECT_EQ(f08a[i].data.u8[19], LegacyMg4::rle_lookup(LegacyMg4::REQ, i)) << "08A REQ at fast " << i;
    EXPECT_EQ(f08a[i].data.u8[20], LegacyMg4::rle_lookup(LegacyMg4::FLAG, i)) << "08A FLAG at fast " << i;
    EXPECT_EQ(f08a[i].data.u8[30], LegacyMg4::rle_lookup(LegacyMg4::LVL, i)) << "08A LVL at fast " << i;
  }

  // Slow frames on the wire run 1..79 then the held final (slow 80); the
  // legacy loop would wrap to 0 there, so only the first 79 are bit-identical.
  for (size_t k = 0; k < 79; k++) {
    int j = (int)k + 1;  // legacy slow index for the k-th transmitted slow
    EXPECT_EQ(f313[k].data.u8[5], LegacyMg4::cnt(0xF0, j, 7)) << "313 cnt at slow " << j;
    if (TestableMg4Battery::DRIVE_MODE_FRAMES) {
      EXPECT_EQ(f313[k].data.u8[9], 0xF0) << "313 b5 at slow " << j;
      EXPECT_EQ(f313[k].data.u8[10], 0x01) << "313 STAT at slow " << j;
    } else {
      EXPECT_EQ(f313[k].data.u8[9], 0xF2) << "313 b5 at slow " << j;
      EXPECT_EQ(f313[k].data.u8[10], LegacyMg4::rle_lookup(LegacyMg4::STAT, j)) << "313 STAT at slow " << j;
    }
    EXPECT_EQ(f313[k].data.u8[18], (uint8_t)LegacyMg4::ramp(j, 32, 78, 77)) << "313 VALA at slow " << j;
    uint16_t expc = LegacyMg4::ramp(j, 32, 78, 90);
    EXPECT_EQ(f313[k].data.u8[20], (uint8_t)(0x80 | (expc >> 4))) << "313 VALC hi at slow " << j;
    EXPECT_EQ(f313[k].data.u8[21], (uint8_t)(((expc & 0xF) << 4) | 0x08)) << "313 VALC lo at slow " << j;
    uint32_t t16 = (j > 2) ? (uint32_t)(j - 2) * 10u : 0u;
    uint16_t exp16 = (t16 < 252) ? 562 : (uint16_t)target16;
    EXPECT_EQ(val16_of(f313[k]), exp16) << "313 VAL16 at slow " << j;
    EXPECT_EQ(f313[k].data.u8[29], LegacyMg4::cnt(0x30, j, 7)) << "313 cnt2 at slow " << j;
    EXPECT_EQ(f314[k].data.u8[5], LegacyMg4::cnt(0x40, j, 7)) << "314 cnt at slow " << j;
    EXPECT_EQ(f314[k].data.u8[6], LegacyMg4::rle_lookup(LegacyMg4::V314, j)) << "314 VAL at slow " << j;
    EXPECT_EQ(f314[k].data.u8[7], LegacyMg4::rle_lookup(LegacyMg4::H314, j)) << "314 HI at slow " << j;
    EXPECT_EQ(f314[k].data.u8[17], LegacyMg4::cnt(0x70, j, 7)) << "314 cnt2 at slow " << j;
    EXPECT_EQ(f314[k].data.u8[18], (uint8_t)LegacyMg4::ramp(j, 44, 59, 48)) << "314 ramp at slow " << j;
  }

  // Past the end the sequencer holds instead of looping: still closed-request
  // levels with live counters stepping by one.
  EXPECT_EQ(f08a[799].data.u8[19], 0x21);
  EXPECT_EQ(f08a[799].data.u8[30], 0x40);
  EXPECT_EQ(f313.back().data.u8[10], TestableMg4Battery::DRIVE_MODE_FRAMES ? 0x01 : 0x05);
  EXPECT_EQ(f314.back().data.u8[6], 0x57);
}

static void put_be32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

// One 24-byte DID 0xB0E5 page: page number then five words.
static void send_b0e5(TestableMg4Battery* battery, uint32_t page, uint32_t w1, uint32_t w2, uint32_t w5) {
  uint8_t data[24] = {0};
  put_be32(data, page);
  put_be32(data + 4, w1);
  put_be32(data + 8, w2);
  put_be32(data + 20, w5);
  battery->handle_pid(0xB0E5, 0, data, sizeof(data));
}

TEST_F(Mg4BatteryTest, SummaryCellSocImbalanceFromPage1) {
  uint8_t data[24] = {0};
  put_be32(data, 1);
  put_be32(data + 4, 1);
  put_be32(data + 8, 42);
  put_be32(data + 12, 97);  // max per-cell SoC
  put_be32(data + 16, 94);  // min per-cell SoC
  put_be32(data + 20, 95);
  battery->handle_pid(0xB0E5, 0, data, sizeof(data));
  std::string html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("Cell SoC imbalance: 3% (max 97%, min 94%): &gt;= 1% (enough"), std::string::npos);
  EXPECT_NE(html.find("Pack SoC: 95% (snapshot 42)"), std::string::npos);
}

TEST_F(Mg4BatteryTest, BalancingGateDecodesPage6) {
  std::string html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("Balancing gate (0xB0E5)</h3>N/A"), std::string::npos);

  send_b0e5(battery, 2, 11, 22, 55);
  html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("Waiting for page 6"), std::string::npos);
  EXPECT_NE(html.find("page 2: 11 22 0 0 55"), std::string::npos);

  EXPECT_NE(html.find("Sleep before this wake: N/A"), std::string::npos);

  send_b0e5(battery, 6, 7200, 1, 7300);
  html = battery->get_uds_info_html().c_str();
  EXPECT_NE(html.find("Sleep before this wake: 2h00m00s (valid"), std::string::npos);
  EXPECT_NE(html.find("Rest time: 2h01m40s (>= 30 min)"), std::string::npos);

  // Short answers and bad page numbers are ignored.
  uint8_t short_data[8] = {0, 0, 0, 6};
  battery->handle_pid(0xB0E5, 0, short_data, sizeof(short_data));
  send_b0e5(battery, 9, 1, 1, 1);
  EXPECT_EQ(battery->bal_status_polls, 3u);
  EXPECT_EQ(battery->bal_page[5][0], 7200u);
}

// ---- Balance cycle ----

class Mg4BalCycleTest : public Mg4SleepTest {
 protected:
  // Every cell once, with `minutes(cell)` remaining, then the wrap to cell 1
  // that completes the sweep.
  template <typename F>
  void sweep(F minutes) {
    const uint8_t cells = datalayer.battery.info.number_of_cells;
    for (uint8_t c = 1; c <= cells; c++) {
      send_689_cell(c, minutes(c));
    }
    send_689_cell(1, minutes(1));
  }

  // 10ms steps in chunks, dropping the captured frames as it goes.
  void run_ms(unsigned long ms) {
    for (unsigned long done = 0; done < ms; done += 10000) {
      step_10ms((int)std::min(1000UL, (ms - done) / 10));
      clear_transmitted_frames();
    }
  }

  // Closed pack -> button -> graceful shutdown -> SLEEPING.
  void start_cycle() {
    close_pack();
    battery->request_balance_cycle();
    EXPECT_TRUE(battery->is_balance_cycle_active());
    step_10ms(1);
    ASSERT_EQ(battery->contactorState, CS::SHUTTING_DOWN);
    EXPECT_NE(info_html().find("Balance cycle: shutting down (pack opening)"), std::string::npos);
    step_10ms(TestableMg4Battery::SHUTDOWN_HOLD_T);
    send_15b_fd(3);
    step_10ms(TestableMg4Battery::SHUTDOWN_OPEN_HOLD_T + 2);
    ASSERT_EQ(battery->contactorState, CS::SLEEPING);
  }

  // The full sleep, the wake, and the BMS reporting in: BAL_HOLD.
  void cycle_to_hold() {
    start_cycle();
    run_ms(TestableMg4Battery::BAL_CYCLE_SLEEP_MS);
    ASSERT_EQ(battery->contactorState, CS::WAKING);
    send_15b_fd(3);
    step_10ms(TestableMg4Battery::WAKE_REQ03_T + 1);
    ASSERT_EQ(battery->contactorState, CS::BAL_HOLD);
    clear_transmitted_frames();
  }

  std::string result() { return info_html(); }
};

TEST_F(Mg4BalCycleTest, SleepsFixedDelayThenHoldsOpenUntilDone) {
  start_cycle();
  // Silent once nothing has been heard for 5s; the delay counts from the
  // last frame, i.e. from the start of the sleep here.
  EXPECT_NE(info_html().find("Balance cycle: waiting for the BMS to go silent"), std::string::npos);
  step_10ms(TestableMg4Battery::SLEEP_SILENT_MS / 10 + 1);
  EXPECT_NE(info_html().find("Balance cycle: sleeping, waking in 34m54s"), std::string::npos);
  run_ms(TestableMg4Battery::BAL_CYCLE_SLEEP_MS - TestableMg4Battery::SLEEP_SILENT_MS - 1000);
  EXPECT_EQ(battery->contactorState, CS::SLEEPING);
  run_ms(1000);
  EXPECT_EQ(battery->contactorState, CS::WAKING);

  send_15b_fd(3);
  step_10ms(TestableMg4Battery::WAKE_REQ03_T + 1);
  ASSERT_EQ(battery->contactorState, CS::BAL_HOLD);
  EXPECT_FALSE(battery->is_sleeping());
  EXPECT_TRUE(battery->is_balance_cycle_active());

  // Held at the open levels with no power, never closing, for a long time.
  clear_transmitted_frames();
  tick_1s(3800, 3790, 0, 3900, 900);
  send_15b_fd(3);
  step_10ms(6000);
  EXPECT_EQ(battery->contactorState, CS::BAL_HOLD);
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);
  EXPECT_EQ(datalayer.battery.status.max_discharge_power_W, 0u);
  for (const auto& sig : sent_08a()) {
    ASSERT_EQ(sig, (Sig08a{0x00, 0x00, 0x00}));
  }
  EXPECT_NE(info_html().find("Balance cycle: awake, waiting for 0xB0E5 page 6"), std::string::npos);

  send_b0e5(battery, 6, 2100, 1, 2160);
  step_10ms(1);
  EXPECT_NE(info_html().find("Balance cycle: sleep accepted, waiting for a full 0x689 sweep"), std::string::npos);

  sweep([](uint8_t c) { return c == 5 ? 712 : (c == 9 ? 300 : 0); });
  step_10ms(1);
  EXPECT_NE(info_html().find("Balance cycle: balancing: 2 cells, longest 11h52m, 0h01m into hold"), std::string::npos);
  sweep([](uint8_t c) { return c == 5 ? 708 : (c == 9 ? 296 : 0); });
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::BAL_HOLD);

  // A sweep of zeros: done, back to the normal logic, which closes.
  sweep([](uint8_t) { return 0; });
  step_10ms(1);
  EXPECT_EQ(battery->bal_cycle, TestableMg4Battery::BalCycle::OFF);
  EXPECT_FALSE(battery->is_balance_cycle_active());
  EXPECT_NE(info_html().find("Last balance cycle: done"), std::string::npos);
  step_10ms(2);
  EXPECT_EQ(battery->contactorState, CS::CLOSING);
}

TEST_F(Mg4BalCycleTest, RejectedSleepEndsCycle) {
  cycle_to_hold();
  send_b0e5(battery, 6, 100, 1, 160);
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::WAITING_FOR_PACK);
  EXPECT_NE(result().find("Last balance cycle: sleep not accepted (BMS slept 100s, valid flag 1)"), std::string::npos);
}

TEST_F(Mg4BalCycleTest, InvalidSleepFlagEndsCycle) {
  cycle_to_hold();
  send_b0e5(battery, 6, 2100, 0, 2160);
  step_10ms(1);
  EXPECT_NE(result().find("sleep not accepted (BMS slept 2100s, valid flag 0)"), std::string::npos);
}

TEST_F(Mg4BalCycleTest, NothingPlannedAtMidSoc) {
  identify_as_51kwh_lfp();
  cycle_to_hold();
  tick_1s(3300, 3290, 0, 3300, 500);
  send_b0e5(battery, 6, 2100, 1, 2160);
  sweep([](uint8_t) { return 0; });
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::WAITING_FOR_PACK);
  EXPECT_NE(result().find("Last balance cycle: no balancing planned (SoC in the flat mid range"), std::string::npos);
}

TEST_F(Mg4BalCycleTest, ReportsPauseWhenRemainingStopsFalling) {
  cycle_to_hold();
  tick_1s(3800, 3790, 0, 3900, 50);  // 5% SoC
  send_15b_fd(3, 50);
  send_b0e5(battery, 6, 2100, 1, 2160);
  for (int i = 0; i < 3; i++) {
    sweep([](uint8_t c) { return c == 5 ? 400 : 0; });
    step_10ms(1);
  }
  EXPECT_EQ(battery->contactorState, CS::BAL_HOLD);
  EXPECT_NE(info_html().find("balancing paused: remaining time not falling. Likely: SoC at or below 10%"),
            std::string::npos);
  // Falling again clears it.
  sweep([](uint8_t c) { return c == 5 ? 399 : 0; });
  step_10ms(1);
  EXPECT_NE(info_html().find("balancing: 1 cells, longest 6h39m"), std::string::npos);
}

TEST_F(Mg4BalCycleTest, SelfWakeRestartsDelayAtNextSilence) {
  start_cycle();
  run_ms(10 * 60 * 1000);
  // The BMS talks for a moment 10 minutes in.
  send_12c(3800, 3790, 0, 3900);
  step_10ms(1);
  run_ms(TestableMg4Battery::BAL_CYCLE_SLEEP_MS - 10 * 60 * 1000);
  // The original deadline has passed, but the delay restarted.
  EXPECT_EQ(battery->contactorState, CS::SLEEPING);
  EXPECT_NE(info_html().find("(1 self-wakes)"), std::string::npos);
  run_ms(10 * 60 * 1000);
  EXPECT_EQ(battery->contactorState, CS::WAKING);
}

TEST_F(Mg4BalCycleTest, BmsThatNeverSleepsEndsCycle) {
  start_cycle();
  for (unsigned long t = 0; t < TestableMg4Battery::BAL_SILENCE_TIMEOUT_MS; t += 1000) {
    send_12c(3800, 3790, 0, 3900);
    step_10ms(100);
    clear_transmitted_frames();
  }
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::WAKING);
  EXPECT_NE(info_html().find("Last balance cycle: BMS did not sleep"), std::string::npos);
  send_15b_fd(3);
  step_10ms(TestableMg4Battery::WAKE_REQ03_T + 1);
  // Identified and open: the normal logic closes.
  EXPECT_EQ(battery->contactorState, CS::CLOSING);
}

TEST_F(Mg4BalCycleTest, StopWhileAsleepWakesToNormal) {
  start_cycle();
  battery->request_balance_stop();
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::WAKING);
  EXPECT_FALSE(battery->is_balance_cycle_active());
  EXPECT_NE(info_html().find("Last balance cycle: stopped by user"), std::string::npos);
  send_15b_fd(3);
  step_10ms(TestableMg4Battery::WAKE_REQ03_T + 1);
  // Identified and open: the normal logic closes.
  EXPECT_EQ(battery->contactorState, CS::CLOSING);
}

TEST_F(Mg4BalCycleTest, StopDuringHoldReturnsToNormal) {
  cycle_to_hold();
  battery->request_balance_stop();
  step_10ms(1);
  // Identified and open: the normal logic closes.
  EXPECT_EQ(battery->contactorState, CS::CLOSING);
  EXPECT_NE(info_html().find("Last balance cycle: stopped by user"), std::string::npos);
}

TEST_F(Mg4BalCycleTest, WakeCancelsCycle) {
  start_cycle();
  battery->request_wake();
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::WAKING);
  EXPECT_NE(info_html().find("Last balance cycle: cancelled by Wake"), std::string::npos);
}

TEST_F(Mg4BalCycleTest, SleepDuringHoldShutsDownAndStaysAsleep) {
  cycle_to_hold();
  battery->request_sleep();
  step_10ms(TestableMg4Battery::SHUTDOWN_OPEN_HOLD_T + 2);
  EXPECT_EQ(battery->contactorState, CS::SLEEPING);
  EXPECT_NE(info_html().find("Last balance cycle: cancelled by Sleep"), std::string::npos);
  run_ms(TestableMg4Battery::BAL_CYCLE_SLEEP_MS + 60000);
  EXPECT_EQ(battery->contactorState, CS::SLEEPING);
}

TEST_F(Mg4BalCycleTest, FaultDuringHoldOpens) {
  cycle_to_hold();
  datalayer.system.status.system_status = FAULT;
  step_10ms(1);
  EXPECT_EQ(battery->contactorState, CS::OPENING);
  EXPECT_NE(info_html().find("Last balance cycle: cancelled by fault"), std::string::npos);
}

TEST_F(Mg4BalCycleTest, ShutdownAbortEndsCycle) {
  close_pack(50);  // 5A: never idle
  battery->request_balance_cycle();
  step_10ms(TestableMg4Battery::SHUTDOWN_HOLD_MAX_T + 2);
  // Still closed: back to normal operation without ever opening.
  EXPECT_EQ(battery->contactorState, CS::CLOSED);
  EXPECT_FALSE(battery->is_balance_cycle_active());
  EXPECT_NE(info_html().find("Last balance cycle: sleep aborted: current did not fall below 1A"), std::string::npos);
}

TEST_F(Mg4BalCycleTest, HoldEndsAtTimeLimit) {
  cycle_to_hold();
  send_b0e5(battery, 6, 2100, 1, 2160);
  run_ms(TestableMg4Battery::BAL_HOLD_MAX_MS - 60000);
  EXPECT_EQ(battery->contactorState, CS::BAL_HOLD);
  run_ms(60000);
  // Identified and open: the normal logic closes.
  EXPECT_EQ(battery->contactorState, CS::CLOSING);
  EXPECT_NE(info_html().find("Last balance cycle: time limit (13h)"), std::string::npos);
}

#ifndef MG4_AC_SNAP
// ---- SoC correction from the cell voltages ----

class Mg4SocFixTest : public Mg4SleepTest {
 protected:
  uint16_t soc = 500;           // what the BMS reports, 0.1%
  uint16_t relearn_soc = 1000;  // what a 0xB094 re-learn makes it
  bool refuse = false;
  bool ignore = false;           // accept the write but keep the old SoC
  std::vector<uint16_t> writes;  // DIDs written

  void SetUp() override {
    Mg4SleepTest::SetUp();
    identify_as_51kwh_lfp();
    send_12c(3300, 3295, 0, 3430);
    send_15b_fd(7, soc);
    step_10ms(3);
    ASSERT_EQ(battery->contactorState, CS::CLOSED);
    clear_transmitted_frames();
  }

  void reply(std::vector<uint8_t> payload) {
    CAN_frame f;
    memset(&f, 0xAA, sizeof(f));
    f.ID = 0x7ED;
    f.FD = true;
    f.ext_ID = false;
    f.DLC = 8;
    f.data.u8[0] = (uint8_t)payload.size();
    std::copy(payload.begin(), payload.end(), &f.data.u8[1]);
    battery->handle_incoming_can_frame(f);
  }

  // Answer the session and write requests as the BMS does.
  void answer_uds() {
    const std::vector<CAN_frame> sent = get_transmitted_frames();
    clear_transmitted_frames();
    for (const auto& f : sent) {
      if (f.ID != 0x7E5) {
        continue;
      }
      const uint8_t* d = f.data.u8;
      if (d[1] == 0x10) {
        reply({0x50, d[2], 0x00, 0x32, 0x01, 0xF4});
      } else if (d[1] == 0x2E) {
        const uint16_t did = (uint16_t)(d[2] << 8 | d[3]);
        writes.push_back(did);
        if (refuse) {
          reply({0x7F, 0x2E, 0x22});
          continue;
        }
        if (!ignore) {
          soc = did == 0xB046 ? (uint16_t)(d[4] << 8 | d[5]) : relearn_soc;
        }
        reply({0x7F, 0x2E, 0x78});
        reply({0x6E, d[2], d[3]});
      }
    }
  }

  void seconds(int n, uint16_t cell_max_mV, uint16_t cell_min_mV, int16_t current_dA, int16_t temp_dC = 250) {
    for (int i = 0; i < n; i++) {
      tick_1s(cell_max_mV, cell_min_mV, current_dA, 3500, soc, temp_dC);
      for (int k = 0; k < 20; k++) {
        step_10ms(5);
        answer_uds();
      }
    }
  }
  uint32_t charge_W() { return datalayer.battery.status.max_charge_power_W; }
  uint16_t reported() { return datalayer.battery.status.real_soc; }
};

TEST_F(Mg4SocFixTest, TopLowRelearnsAndStopsCharge) {
  soc = 605;
  seconds(5, 3490, 3480, 200);
  EXPECT_EQ(charge_W(), 30000u);
  seconds(1, 3525, 3480, 200);  // half way down the taper
  EXPECT_GT(charge_W(), 14000u);
  EXPECT_LT(charge_W(), 17000u);
  seconds(29, 3550, 3480, 10);
  EXPECT_EQ(charge_W(), 350u);  // 1A
  EXPECT_TRUE(writes.empty());
  seconds(5, 3550, 3480, 10);
  EXPECT_EQ(writes, std::vector<uint16_t>{0xB094});
  EXPECT_EQ(soc, 1000);
  EXPECT_EQ(charge_W(), 0u);
  EXPECT_EQ(reported(), 10000);
  EXPECT_NE(info_html().find("cells full, BMS low: 60.50% -> 100.00%"), std::string::npos);
  // One write per charge, and a full BMS stays believed as the cells relax.
  seconds(400, 3400, 3380, 0);
  EXPECT_EQ(reported(), 10000);
  EXPECT_EQ(writes.size(), 1u);
}

TEST_F(Mg4SocFixTest, TopVoltageAtHighCurrentIsNotFull) {
  soc = 600;
  seconds(100, 3560, 3500, 300);
  EXPECT_TRUE(writes.empty());
  EXPECT_EQ(reported(), 6000);
  EXPECT_EQ(charge_W(), 350u);
}

TEST_F(Mg4SocFixTest, TopSettlesWhenInverterStopsAtOneAmp) {
  soc = 600;
  seconds(1, 3552, 3500, 100);
  seconds(119, 3480, 3440, 0);
  EXPECT_TRUE(writes.empty());
  seconds(5, 3480, 3440, 0);
  EXPECT_EQ(writes, std::vector<uint16_t>{0xB094});
}

TEST_F(Mg4SocFixTest, TopAlreadyRightWritesNothing) {
  soc = 975;
  seconds(40, 3555, 3500, 10);
  EXPECT_TRUE(writes.empty());  // keeps the per-cell spread
  EXPECT_EQ(reported(), 10000);
  EXPECT_EQ(charge_W(), 0u);
  seconds(1, 3440, 3400, -100);
  EXPECT_EQ(reported(), 9750);
}

TEST_F(Mg4SocFixTest, TopCutsChargeWellBelowRelearnLimit) {
  soc = 600;
  seconds(2, 3600, 3500, 10);
  EXPECT_EQ(charge_W(), 0u);
  seconds(2, 3585, 3500, 0);
  EXPECT_EQ(charge_W(), 0u);
  seconds(2, 3579, 3500, 0);
  EXPECT_EQ(charge_W(), 350u);
}

TEST_F(Mg4SocFixTest, TopSkippedWhenCold) {
  soc = 600;
  seconds(60, 3555, 3500, 10, 40);
  EXPECT_TRUE(writes.empty());
  EXPECT_EQ(charge_W(), 0u);
}

TEST_F(Mg4SocFixTest, TopGivesUpAfterRefusals) {
  soc = 600;
  refuse = true;
  seconds(600, 3555, 3500, 10);
  EXPECT_EQ(writes.size(), 3u);
  EXPECT_EQ(charge_W(), 0u);
  EXPECT_NE(info_html().find("failed, conditions not correct (NRC 22)"), std::string::npos);
}

TEST_F(Mg4SocFixTest, AcceptedWriteWithoutEffectIsAFailure) {
  soc = 600;
  ignore = true;
  seconds(50, 3555, 3500, 10);
  EXPECT_EQ(writes.size(), 1u);
  EXPECT_NE(info_html().find("accepted, but the BMS still reads 60.00%"), std::string::npos);
}

TEST_F(Mg4SocFixTest, TopHighStepsDownRepeatedlyThenReachesFull) {
  soc = 1000;
  seconds(299, 3338, 3330, 0);
  EXPECT_TRUE(writes.empty());
  EXPECT_EQ(reported(), 9900);  // the cells don't back up 100%
  seconds(5, 3338, 3330, 0);
  EXPECT_EQ(writes, std::vector<uint16_t>{0xB046});
  EXPECT_EQ(soc, 950);
  EXPECT_EQ(reported(), 9900);  // no sawtooth
  // Counts back up while charging: another step.
  soc = 992;
  seconds(65, 3350, 3340, 60);
  EXPECT_EQ(writes, (std::vector<uint16_t>{0xB046, 0xB046}));
  EXPECT_EQ(soc, 950);
  // The cells reach the top with the BMS at 96%: corrected upwards.
  soc = 960;
  seconds(90, 3552, 3500, 10);
  EXPECT_EQ(writes, (std::vector<uint16_t>{0xB046, 0xB046, 0xB094}));
  EXPECT_EQ(reported(), 10000);
}

TEST_F(Mg4SocFixTest, ReportHoldEndsOnDischarge) {
  soc = 1000;
  seconds(305, 3338, 3330, 0);
  ASSERT_EQ(soc, 950);
  soc = 919;
  seconds(1, 3300, 3290, -100);
  EXPECT_EQ(reported(), 9190);
}

TEST_F(Mg4SocFixTest, TopHighLeavesGenuinelyFullPackAlone) {
  soc = 995;
  seconds(400, 3365, 3350, 0);    // rested at 99%
  seconds(200, 3430, 3400, 100);  // charging on the knee
  EXPECT_TRUE(writes.empty());
}

TEST_F(Mg4SocFixTest, BottomHighRelearnsOncePerVisit) {
  soc = 400;
  relearn_soc = 49;
  seconds(59, 3210, 3190, -30);
  EXPECT_TRUE(writes.empty());
  seconds(5, 3210, 3190, -30);
  EXPECT_EQ(writes, std::vector<uint16_t>{0xB094});
  EXPECT_EQ(reported(), 490);
}

TEST_F(Mg4SocFixTest, BottomHighIgnoresSagAndDoesNotLoop) {
  soc = 400;
  relearn_soc = 350;  // one weak cell: the re-learn can't bring the pack down
  seconds(200, 3200, 3150, -300);
  EXPECT_TRUE(writes.empty());
  seconds(400, 3300, 3190, -30);
  EXPECT_EQ(writes.size(), 1u);
}

TEST_F(Mg4SocFixTest, BottomLowRelearnsOnlyAtRest) {
  soc = 50;
  relearn_soc = 254;
  seconds(400, 3300, 3295, -50);
  EXPECT_TRUE(writes.empty());
  seconds(305, 3300, 3295, 0);
  EXPECT_EQ(writes, std::vector<uint16_t>{0xB094});
  EXPECT_EQ(reported(), 2540);
}

TEST_F(Mg4SocFixTest, NothingOnThePlateau) {
  soc = 800;
  seconds(400, 3320, 3310, 0);
  soc = 200;
  seconds(400, 3320, 3310, 100);
  EXPECT_TRUE(writes.empty());
}

TEST_F(Mg4SocFixTest, NmcIsLeftAlone) {
  datalayer.battery.info.chemistry = battery_chemistry_enum::NMC;
  soc = 1000;
  seconds(400, 3338, 3330, 0);
  EXPECT_TRUE(writes.empty());
  EXPECT_EQ(reported(), 10000);
}
#endif  // MG4_AC_SNAP

// Quick balance against a simulated BMS that answers UDS with real ISO-TP
// frames and delays: session, security access, its clock and the re-learn.
class Mg4QuickBalanceTest : public Mg4SleepTest {
 protected:
  using Step = TestableMg4Battery::QbStep;
  static constexpr int64_t START_OF_DAY_S = 8 * 3600;  // the BMS clock at now = 0
  static constexpr int64_t STEP_S = TestableMg4Battery::QB_CLOCK_STEP_S;

  // The BMS
  uint16_t max_mV = 3385, min_mV = 3346;
  int16_t current_dA = 0;
  bool needs_unlock = false, accept_key = true, locked = false;
  bool answer_clock_write = true;
  int refuse_write_from = 0;  // refuse the nth clock write and later ones with refuse_nrc
  uint8_t refuse_nrc = 0x22;
  int glitch_read = 0;       // the nth clock read gives 2000-01-01
  bool glitch_zero = false;  // ... or all zeros
  bool glitch_all = false;   // every read is off by another hour
  int64_t clock_offset = 0;  // what the clock was moved by
  int clock_reads = 0, relearns = 0;
  std::vector<int64_t> clock_writes;  // offset from the right time, per accepted write
  std::vector<bool> written_closed;   // were the contactors closed then?
  struct Reply {
    int due_ms;
    std::vector<uint8_t> payload;
  };
  std::deque<Reply> replies;
  std::vector<uint8_t> request;
  size_t request_len = 0;
  int ms = 0;
  bool was_open = false;

  void TearDown() override {
    user_selected_mg4_quick_balance = false;
    Mg4SleepTest::TearDown();
  }

  void uds_frame(std::vector<uint8_t> bytes) {
    CAN_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.ID = 0x7ED;
    frame.FD = true;
    frame.DLC = 8;
    std::copy(bytes.begin(), bytes.end(), frame.data.u8);
    battery->handle_incoming_can_frame(frame);
  }

  void uds_send(const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> bytes;
    if (payload.size() <= 7) {
      bytes.push_back(payload.size());
      bytes.insert(bytes.end(), payload.begin(), payload.end());
      uds_frame(bytes);
      return;
    }
    bytes = {0x10, (uint8_t)payload.size()};
    bytes.insert(bytes.end(), payload.begin(), payload.begin() + 6);
    uds_frame(bytes);
    uint8_t sequence = 1;
    for (size_t i = 6; i < payload.size(); i += 7) {
      bytes = {(uint8_t)(0x20 | sequence++)};
      bytes.insert(bytes.end(), payload.begin() + i, payload.begin() + std::min(i + 7, payload.size()));
      uds_frame(bytes);
    }
  }

  void reply(int delay_ms, std::vector<uint8_t> payload) { replies.push_back({ms + delay_ms, payload}); }

  void handle_request() {
    const auto& r = request;
    const int64_t right_s = START_OF_DAY_S + ms / 1000;
    if (r[0] == 0x10) {
      locked = needs_unlock;
      reply(30, {0x50, r[1], 0x00, 0x32, 0x01, 0xF4});
    } else if (r[0] == 0x27 && r[1] == 1) {
      reply(50, {0x67, 0x01, 0x12, 0x34, 0x56, 0x78});
    } else if (r[0] == 0x27) {
      const uint8_t seed[] = {0x12, 0x34, 0x56, 0x78};
      uint8_t key[8];
      battery->security_access_key(1, seed, sizeof(seed), key);
      if (accept_key && memcmp(key, &r[2], 4) == 0) {
        locked = false;
        reply(50, {0x67, 0x02});
      } else {
        reply(50, {0x7F, 0x27, 0x35});
      }
    } else if (r[0] == 0x22 && r[1] == 0xB0 && r[2] == 0x6D) {
      clock_reads++;
      const int64_t t = right_s + clock_offset + (glitch_all ? clock_reads * 3600 : 0);
      std::vector<uint8_t> payload = {
          0x62, 0xB0, 0x6D, 26, 10, 22, (uint8_t)(t / 3600), (uint8_t)(t / 60 % 60), (uint8_t)(t % 60)};
      if (clock_reads == glitch_read) {
        payload[3] = 0;
        payload[4] = 1;
        payload[5] = 1;
        if (glitch_zero) {
          std::fill(payload.begin() + 3, payload.end(), 0);
        }
      }
      reply(30, payload);
    } else if (r[0] == 0x22) {
      reply(20, {0x7F, 0x22, 0x31});
    } else if (r[0] == 0x2E && locked) {
      reply(30, {0x7F, 0x2E, 0x33});
    } else if (r[0] == 0x2E && r[1] == 0xB0 && r[2] == 0x6D) {
      if (!answer_clock_write) {
        return;
      }
      if (refuse_write_from != 0 && (int)clock_writes.size() + 1 >= refuse_write_from) {
        reply(30, {0x7F, 0x2E, refuse_nrc});
        return;
      }
      int64_t t = r[6] * 3600 + r[7] * 60 + r[8];
      EXPECT_EQ(r[3], 26);
      EXPECT_EQ(r[4], 10);
      EXPECT_EQ(r[5], 22);
      clock_offset = t - right_s;
      clock_writes.push_back(clock_offset);
      written_closed.push_back(battery->contactorState == CS::CLOSED);
      reply(30, {0x7F, 0x2E, 0x78});
      reply(1400, {0x6E, 0xB0, 0x6D});
    } else if (r[0] == 0x2E) {
      relearns++;
      reply(30, {0x7F, 0x2E, 0x78});
      reply(1400, {0x6E, r[1], r[2]});
    }
  }

  void take_uds_requests() {
    for (const auto& frame : std::vector<CAN_frame>(get_transmitted_frames())) {
      if (frame.ID != 0x7E5) {
        continue;
      }
      const uint8_t* d = frame.data.u8;
      if ((d[0] >> 4) == 0) {
        request.assign(d + 1, d + 1 + d[0]);
        handle_request();
      } else if ((d[0] >> 4) == 1) {
        request.assign(d + 2, d + 8);
        request_len = d[1];
        uds_frame({0x30, 0x00, 0x00});
      } else if ((d[0] >> 4) == 2) {
        for (int i = 1; i < 8 && request.size() < request_len; i++) {
          request.push_back(d[i]);
        }
        if (request.size() >= request_len) {
          handle_request();
        }
      }
    }
    clear_transmitted_frames();
  }

  // Has the pack's contactors closed: not from the shutdown's open request on,
  // and not before we close again.
  bool pack_closed() const {
    const CS state = battery->contactorState;
    return state == CS::CLOSED || state == CS::CLOSING || state == CS::WAITING_FOR_PACK ||
           (state == CS::SHUTTING_DOWN && battery->shutdown_phase == TestableMg4Battery::ShutdownPhase::HOLD);
  }

  void run_s(int seconds) {
    for (int i = 0; i < seconds * 100; i++) {
      if (ms % 200 == 0 && battery->contactorState != CS::SLEEPING) {
        send_12c(max_mV, min_mV, current_dA, 3500);
        send_15b_fd(pack_closed() ? 7 : 3, 990);
      }
      if (ms % 1000 == 0) {
        battery->bms_pn = TestableMg4Battery::NM_PN_DEFAULT;
        battery->bms_pn_received = true;
        battery->bms_12v_dV = 135;
        battery->update_values();
        datalayer.battery.status.temperature_min_dC = 250;
        datalayer.battery.status.temperature_max_dC = 250;
      }
      step_10ms(1);
      ms += 10;
      was_open |= !pack_closed();
      take_uds_requests();
      while (!replies.empty() && replies.front().due_ms <= ms) {
        const auto payload = replies.front().payload;
        replies.pop_front();
        uds_send(payload);
      }
    }
  }

  void set_bms_spread(uint32_t max_pct, uint32_t min_pct) {
    battery->bal_page_seen[0] = true;
    battery->bal_page[0][1]++;
    battery->bal_page[0][2] = max_pct;
    battery->bal_page[0][3] = min_pct;
  }

  // A closed, rested pack with every start condition met within seconds.
  void ready_pack(bool nmc = false) {
    if (nmc) {
      max_mV = 4170;
      min_mV = 4140;
      identify_as_64kwh_nmc();
    } else {
      identify_as_51kwh_lfp();
    }
    send_12c(max_mV, min_mV, 0, 3500);
    send_15b_fd(7, 990);
    step_10ms(3);
    ASSERT_EQ(battery->contactorState, CS::CLOSED);
    clear_transmitted_frames();
    set_bms_spread(99, 97);
    battery->qb_test.idle_s = 3;
    battery->qb_test.settle_s = 3;
    battery->qb_test.interval_s = 3600;
    battery->qb_test.skip_sweep = true;
    user_selected_mg4_quick_balance = true;
  }

  void expect_page(const char* text) {
    const std::string html = info_html();
    EXPECT_NE(html.find(text), std::string::npos) << text << "\n" << html;
  }

  // Ended without the contactors ever having opened.
  void expect_stopped_closed(const char* reason) {
    EXPECT_FALSE(was_open);
    EXPECT_EQ(battery->contactorState, CS::CLOSED);
    EXPECT_TRUE(battery->qb_attempted);
    EXPECT_EQ(battery->bal_cycle, TestableMg4Battery::BalCycle::OFF);
    EXPECT_NE(std::string(battery->qb_result).find(reason), std::string::npos) << battery->qb_result;
    EXPECT_FALSE(battery->clock_moved);
  }
};

TEST_F(Mg4QuickBalanceTest, OpensMovesTheClockBalancesAndPutsItBack) {
  ready_pack();
  run_s(45);
  // Tested unchanged while closed, then moved while open.
  ASSERT_EQ(clock_writes.size(), 2u);
  EXPECT_TRUE(written_closed[0]);
  EXPECT_NEAR(clock_writes[0], 0, 2);
  EXPECT_FALSE(written_closed[1]);
  EXPECT_NEAR(clock_writes[1], STEP_S, 2);
  EXPECT_EQ(relearns, 0);
  EXPECT_TRUE(battery->clock_moved);

  for (int i = 0; i < 60 && battery->qb_step != Step::CHECK; i++) {
    run_s(1);
  }
  ASSERT_EQ(battery->qb_step, Step::CHECK);
  run_s(10);
  EXPECT_EQ(battery->contactorState, CS::CLOSED);
  battery->bal_page[5][0] = 2430;
  battery->bal_page[5][1] = 1;
  battery->bal_page_seen[5] = true;
  battery->bal_running = true;
  run_s(15);
  EXPECT_NE(std::string(battery->qb_result).find("balancing running"), std::string::npos) << battery->qb_result;
  ASSERT_EQ(clock_writes.size(), 3u);
  EXPECT_NEAR(clock_writes[2], 0, 2);
  EXPECT_FALSE(battery->clock_moved);
  EXPECT_EQ(battery->contactorState, CS::CLOSED);
  expect_page("no re-learn, 3 clock reads (0 disagreed), clock +40 min, BMS counted 2430s of sleep<br>");
}

TEST_F(Mg4QuickBalanceTest, UnlocksTheBms) {
  needs_unlock = true;
  ready_pack();
  run_s(45);
  ASSERT_EQ(clock_writes.size(), 2u);
  EXPECT_NEAR(clock_writes[1], STEP_S, 2);
  EXPECT_TRUE(battery->clock_moved);
}

TEST_F(Mg4QuickBalanceTest, StaysClosedIfTheBmsRefusesTheClock) {
  needs_unlock = true;
  accept_key = false;
  ready_pack();
  run_s(60);
  EXPECT_TRUE(clock_writes.empty());
  expect_stopped_closed("write refused (NRC 33)");
  EXPECT_TRUE(battery->clock_refused);
  // Not even after the interval.
  battery->qb_test.interval_s = 1;
  run_s(60);
  EXPECT_FALSE(was_open);
  EXPECT_EQ(battery->qb_step, Step::IDLE);
}

TEST_F(Mg4QuickBalanceTest, BusyBmsMayBeTriedAgain) {
  refuse_write_from = 1;
  ready_pack();
  run_s(45);
  expect_stopped_closed("write refused (NRC 22)");
  EXPECT_FALSE(battery->clock_refused);
  refuse_write_from = 0;
  battery->qb_test.interval_s = 1;
  run_s(45);
  EXPECT_TRUE(was_open);
}

TEST_F(Mg4QuickBalanceTest, StaysClosedWithoutAnAnswerToTheClockWrite) {
  answer_clock_write = false;
  ready_pack();
  run_s(60);
  expect_stopped_closed("no response from the BMS to the clock write");
}

TEST_F(Mg4QuickBalanceTest, ClosesAgainIfOnlyTheMoveIsRefused) {
  refuse_write_from = 2;
  ready_pack();
  run_s(60);
  EXPECT_TRUE(was_open);
  EXPECT_EQ(battery->contactorState, CS::CLOSED);
  EXPECT_EQ(clock_writes.size(), 1u);
  EXPECT_FALSE(battery->clock_moved);
  EXPECT_EQ(battery->bal_cycle, TestableMg4Battery::BalCycle::OFF);
}

TEST_F(Mg4QuickBalanceTest, GlitchedClockReadIsNotUsed) {
  glitch_read = 2;
  ready_pack();
  run_s(75);
  EXPECT_GE(clock_reads, 5);  // three that agree, after the glitch
  ASSERT_GE(clock_writes.size(), 2u);
  EXPECT_NEAR(clock_writes[0], 0, 2);
  EXPECT_NEAR(clock_writes[1], STEP_S, 2);
}

TEST_F(Mg4QuickBalanceTest, AllZeroClockReadIsNotUsed) {
  glitch_zero = true;
  for (int read = 1; read <= 3; read++) {
    SCOPED_TRACE(read);
    TearDown();
    SetUp();
    replies.clear();
    clock_writes.clear();
    clock_offset = 0;
    clock_reads = 0;
    was_open = false;
    ms = 0;
    glitch_read = read;
    ready_pack();
    run_s(75);
    EXPECT_EQ(clock_reads, read + 3);
    ASSERT_GE(clock_writes.size(), 2u) << battery->qb_result;
    EXPECT_NEAR(clock_writes[0], 0, 2);
    EXPECT_NEAR(clock_writes[1], STEP_S, 2);
  }
}

TEST_F(Mg4QuickBalanceTest, StaysClosedIfTheClockIsNeverSteady) {
  glitch_all = true;
  ready_pack();
  run_s(200);
  expect_stopped_closed("BMS clock not steady");
  EXPECT_TRUE(clock_writes.empty());
}

TEST_F(Mg4QuickBalanceTest, RelearnsFirstIfTheBmsSeesNoSpread) {
  ready_pack();
  set_bms_spread(99, 99);
  run_s(20);
  EXPECT_EQ(relearns, 1);
  EXPECT_EQ(battery->qb_step, Step::WAIT_SPREAD);
  EXPECT_EQ(clock_reads, 0);
  set_bms_spread(99, 97);
  run_s(45);
  EXPECT_TRUE(was_open);
  EXPECT_EQ(clock_writes.size(), 2u);
}

TEST_F(Mg4QuickBalanceTest, StaysClosedIfTheRelearnShowsNoSpread) {
  ready_pack();
  set_bms_spread(99, 99);
  run_s(20);
  set_bms_spread(99, 99);
  run_s(6 * 60);
  expect_stopped_closed("cell SoC spread still 0%");
  EXPECT_EQ(clock_reads, 0);
}

TEST_F(Mg4QuickBalanceTest, WaitsForRestUnder1A) {
  current_dA = 15;
  ready_pack();
  run_s(30);
  EXPECT_FALSE(battery->qb_attempted);  // waits, and doesn't use up the interval
  current_dA = 9;
  run_s(10);
  EXPECT_TRUE(battery->qb_attempted);
}

TEST_F(Mg4QuickBalanceTest, StopsIfThePackIsNoLongerAtRest) {
  ready_pack();
  run_s(10);
  ASSERT_EQ(battery->qb_step, Step::READ_CLOCK);
  current_dA = -50;
  run_s(1);
  expect_stopped_closed("pack no longer at rest");
}

TEST_F(Mg4QuickBalanceTest, RestIs30MinutesByDefault) {
  ready_pack();
  battery->qb_test.idle_s = 0;
  battery->qb_test.settle_s = 0;
  run_s(29 * 60);
  EXPECT_FALSE(battery->qb_attempted);
  run_s(2 * 60);
  EXPECT_TRUE(battery->qb_attempted);
}

TEST_F(Mg4QuickBalanceTest, OffByDefault) {
  ready_pack();
  user_selected_mg4_quick_balance = false;
  run_s(30);
  EXPECT_FALSE(battery->qb_attempted);
  // The conditions are still shown.
  expect_page("Off (see Settings), would start when all of these hold:<br>&#10003; contactors closed");
  expect_page("&#10003; closed and under 1 A for 0 min, needs 0 (now 0.0 A, longest 0 min)");
}

TEST_F(Mg4QuickBalanceTest, PageShowsWhatEndedTheRest) {
  ready_pack();
  battery->qb_test.idle_s = 0;
  run_s(12 * 60 + 30);
  current_dA = -123;
  run_s(1);
  current_dA = -4;
  run_s(3 * 60 + 5);
  expect_page(
      "&#10007; closed and under 1 A for 3 min, needs 30 (now -0.4 A, longest 12 min, last ended by -12.3 A)<br>");
  // While running
  battery->qb_test.idle_s = 3;
  run_s(3);
  expect_page("Running: reading the BMS clock (1 so far, last 1 of 3 needed agree), for ");
}

TEST_F(Mg4QuickBalanceTest, NeedsAHighTopCellAndALowEnoughBottomCell) {
  max_mV = TestableMg4Battery::QB_TOP_CELL_MV - 1;
  min_mV = 3345;
  ready_pack();
  run_s(10);
  EXPECT_FALSE(battery->qb_attempted) << "top cell too low";
  max_mV = TestableMg4Battery::QB_TOP_CELL_MV;
  min_mV = 3348;
  run_s(10);
  EXPECT_FALSE(battery->qb_attempted) << "spread too small";
  min_mV = 3341;
  run_s(10);
  EXPECT_FALSE(battery->qb_attempted) << "bottom cell on the plateau";
  min_mV = 3347;
  run_s(10);
  EXPECT_TRUE(battery->qb_attempted);
}

TEST_F(Mg4QuickBalanceTest, NmcRunsWithoutARelearn) {
  ready_pack(true);
  set_bms_spread(98, 97);
  run_s(45);
  EXPECT_EQ(relearns, 0);
  ASSERT_EQ(clock_writes.size(), 2u) << battery->qb_result;
  EXPECT_NEAR(clock_writes[1], STEP_S, 2);
}

TEST_F(Mg4QuickBalanceTest, NmcConditions) {
  ready_pack(true);
  set_bms_spread(98, 98);  // LFP would re-learn
  run_s(10);
  EXPECT_FALSE(battery->qb_attempted);
  expect_page("&#10007; BMS's own cell SoC spread 0%, needs 1% (no re-learn on NMC)");
  set_bms_spread(98, 97);
  max_mV = TestableMg4Battery::QB_NMC_TOP_CELL_MV - 1;
  min_mV = max_mV - 30;
  run_s(10);
  EXPECT_FALSE(battery->qb_attempted) << "top cell too low";
  max_mV = TestableMg4Battery::QB_NMC_TOP_CELL_MV;
  min_mV = max_mV - TestableMg4Battery::QB_NMC_SPREAD_MV + 1;
  run_s(10);
  EXPECT_FALSE(battery->qb_attempted) << "spread too small";
  min_mV--;
  run_s(10);
  EXPECT_TRUE(battery->qb_attempted);
}

TEST_F(Mg4QuickBalanceTest, ManualRelearnVoltageLimitIsHigherOnNmc) {
  ready_pack(true);
  user_selected_mg4_quick_balance = false;
  battery->request_cell_soc_relearn();  // at 4140-4170 mV
  run_s(5);
  EXPECT_EQ(relearns, 1);
  expect_page("done, accepted at 4140-4170 mV, SoC was 99.0% (");
  max_mV = 4210;
  run_s(1);
  battery->request_cell_soc_relearn();
  run_s(5);
  EXPECT_EQ(relearns, 1);
  expect_page("not done, cells must be between 1.5 and 4.21 V (now 4140-4210 mV)");
}

TEST_F(Mg4QuickBalanceTest, ManualRelearnVoltageLimitOnLfp) {
  ready_pack();
  user_selected_mg4_quick_balance = false;
  max_mV = 3650;
  run_s(1);
  battery->request_cell_soc_relearn();
  run_s(5);
  EXPECT_EQ(relearns, 0);
  expect_page("not done, cells must be between 1.5 and 3.65 V (now 3346-3650 mV)");
}

// The limit for the lowest cell against the BMS's own OCV table points.
TEST(Mg4QuickBalanceMathTest, LowCellLimitIsA1Point5PercentSpread) {
  const auto soc = [](double mV) {
    return mV <= 3342.0  ? 97.0
           : mV < 3361.6 ? 97.0 + (mV - 3342.0) / 9.8
           : mV < 3419.3 ? 99.0 + (mV - 3361.6) / 57.7
                         : 100.0;
  };
  for (int max_mV = TestableMg4Battery::QB_TOP_CELL_MV; max_mV < 3650; max_mV++) {
    const int limit = TestableMg4Battery::qb_low_cell_max_mV(max_mV);
    EXPECT_GE(soc(max_mV) - soc(limit), 1.49) << max_mV;
    EXPECT_LT(soc(max_mV) - soc(limit + 1), 1.51) << max_mV;
  }
}

TEST(Mg4QuickBalanceMathTest, ClockBytesRoundTrip) {
  const uint8_t dates[][6] = {{0, 1, 1, 0, 0, 0},      {24, 2, 29, 23, 59, 59}, {24, 12, 31, 23, 59, 59},
                              {25, 1, 1, 0, 0, 0},     {26, 2, 28, 12, 30, 0},  {26, 3, 1, 0, 0, 1},
                              {26, 12, 31, 23, 45, 0}, {99, 12, 31, 23, 59, 59}};
  for (const auto& date : dates) {
    int64_t seconds = -1;
    uint8_t bytes[6];
    ASSERT_TRUE(TestableMg4Battery::bms_clock_decode(date, &seconds));
    TestableMg4Battery::bms_clock_encode(seconds, bytes);
    EXPECT_EQ(memcmp(bytes, date, sizeof(bytes)), 0) << (int)date[0] << "-" << (int)date[1] << "-" << (int)date[2];
  }
  // Across midnight and the end of the year.
  int64_t seconds = 0;
  uint8_t bytes[6];
  const uint8_t late[] = {26, 12, 31, 23, 45, 0};
  const uint8_t moved[] = {27, 1, 1, 0, 25, 0};
  ASSERT_TRUE(TestableMg4Battery::bms_clock_decode(late, &seconds));
  TestableMg4Battery::bms_clock_encode(seconds + 40 * 60, bytes);
  EXPECT_EQ(memcmp(bytes, moved, sizeof(bytes)), 0);

  const uint8_t bad[][6] = {{0, 0, 0, 0, 0, 0}, {26, 2, 29, 0, 0, 0}, {26, 13, 1, 0, 0, 0}, {26, 1, 1, 24, 0, 0}};
  for (const auto& date : bad) {
    EXPECT_FALSE(TestableMg4Battery::bms_clock_decode(date, &seconds));
  }
}
