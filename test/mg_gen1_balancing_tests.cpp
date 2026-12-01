// Drives the MG Gen1 balancing reset loop against a crude simulated BMU, modelled on
// experiments/mg5/emu/docs/balancing_strategy.md:
//  - RTC keeps counting across resets.
//  - The 0x9435 stamp is written at boot + 120 s, then every 600 s.
//  - 11 01 (in an extended session) answers 51 01, then the BMU goes silent and reboots.
//  - At boot + 9.04 s it evaluates the cells if the contactors are still open; balancing is
//    enabled once closed if that evaluation saw a rest > 1800 s.

#include <gtest/gtest.h>
#include <cstring>
#include <string>
#include <vector>

#include "../Software/src/battery/MG-GEN1-BATTERY.h"
#include "../Software/src/datalayer/datalayer.h"

#include "Arduino.h"

const std::vector<CAN_frame>& get_transmitted_frames();
void clear_transmitted_frames();

namespace {

struct FakeBmu {
  // Time is in ms of simulation.
  uint64_t now = 0;
  uint32_t rtc_base = 0;  // RTC (s since 2000) at now == 0
  uint64_t boot_ms = 0;
  uint64_t silent_until = 0;
  uint64_t reset_at = 0;  // pending reboot after 51 01
  uint32_t stamp = 0;
  uint64_t next_stamp_ms = 0;
  bool extended = false;
  bool close_requested = false;
  uint64_t close_req_since = 0;
  bool evaluated = false;
  bool eval_ok = false;
  uint32_t eval_rest = 0;
  uint8_t hv = 1;
  uint64_t closed_since = 0;
  int boots = 0;
  int stamp_writes = 0;
  uint32_t last_eval_rest = 0;
  // ISO-TP multi-frame sending
  std::vector<uint8_t> pending_cf;
  uint64_t last_periodic = 0;
  std::vector<CAN_frame> out;

  uint32_t rtc() const { return rtc_base + (uint32_t)(now / 1000); }

  void boot() {
    boots++;
    boot_ms = now;
    next_stamp_ms = now + 120040;
    extended = false;
    evaluated = false;
    eval_ok = false;
    hv = 1;
    closed_since = 0;
  }

  bool alive() const { return now >= silent_until; }

  void send(uint32_t id, std::initializer_list<uint8_t> bytes) {
    CAN_frame f = {};
    f.ID = id;
    f.DLC = 8;
    int i = 0;
    for (auto b : bytes)
      f.data.u8[i++] = b;
    out.push_back(f);
  }

  void reply(const std::vector<uint8_t>& p) {
    if (p.size() <= 7) {
      CAN_frame f = {};
      f.ID = 0x7ED;
      f.DLC = 8;
      f.data.u8[0] = (uint8_t)p.size();
      for (size_t i = 0; i < p.size(); i++)
        f.data.u8[i + 1] = p[i];
      out.push_back(f);
    } else {
      CAN_frame f = {};
      f.ID = 0x7ED;
      f.DLC = 8;
      f.data.u8[0] = 0x10;
      f.data.u8[1] = (uint8_t)p.size();
      for (int i = 0; i < 6; i++)
        f.data.u8[i + 2] = p[i];
      out.push_back(f);
      pending_cf.assign(p.begin() + 6, p.end());
    }
  }

  void rx(const CAN_frame& f) {
    if (f.ID == 0x08A) {
      const bool req = f.data.u8[5] == 0x02;
      if (req && !close_requested)
        close_req_since = now;
      close_requested = req;
      return;
    }
    if ((f.ID != 0x7E5 && f.ID != 0x7DF) || !alive())
      return;
    const uint8_t pci = f.data.u8[0];
    if ((pci & 0xF0) == 0x30) {
      if (!pending_cf.empty()) {
        CAN_frame c = {};
        c.ID = 0x7ED;
        c.DLC = 8;
        c.data.u8[0] = 0x21;
        for (size_t i = 0; i < pending_cf.size() && i < 7; i++)
          c.data.u8[i + 1] = pending_cf[i];
        out.push_back(c);
        pending_cf.clear();
      }
      return;
    }
    if ((pci & 0xF0) != 0)
      return;
    const uint8_t* d = &f.data.u8[1];
    const uint8_t sid = d[0];
    if (sid == 0x10) {
      extended = d[1] == 0x03;
      reply({0x50, d[1], 0x00, 0x32, 0x01, 0xF4});
    } else if (sid == 0x11) {
      if (!extended) {
        reply({0x7F, 0x11, 0x7E});
        return;
      }
      reply({0x51, 0x01});
      reset_at = now + 40;
    } else if (sid == 0x22) {
      const uint16_t did = (d[1] << 8) | d[2];
      if (did == 0xB06D) {
        // Seconds since 2000 -> y/m/d h:m:s. The test starts on 2026-12-01; good enough for
        // a run of under a day.
        const uint32_t t = rtc() - rtc_base;
        const uint32_t s = 8 * 3600 + t;  // starts at 08:00:00
        reply({0x62, 0xB0, 0x6D, 26, 12, (uint8_t)(1 + s / 86400), (uint8_t)(s / 3600 % 24), (uint8_t)(s / 60 % 60),
               (uint8_t)(s % 60)});
      } else if (did == 0xB064) {
        const uint32_t v = 168000000 + (uint32_t)((now - boot_ms) / 16000) * 16;
        reply({0x62, 0xB0, 0x64, (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v});
      } else {
        reply({0x7F, 0x22, 0x31});
      }
    } else if (sid == 0x14) {
      reply({0x54});
    } else if (sid == 0x19) {
      reply({0x59, 0x02, 0xFF});
    } else {
      reply({0x7F, sid, 0x11});
    }
  }

  void tick() {
    if (reset_at && now >= reset_at) {
      reset_at = 0;
      silent_until = now + 1500;
      boot();
    }
    if (!alive())
      return;
    // Stamp writes
    if (now >= next_stamp_ms) {
      stamp = rtc();
      stamp_writes++;
      next_stamp_ms += 600000;
    }
    const uint64_t age = now - boot_ms;
    if (!evaluated && age >= 9040) {
      evaluated = true;
      if (hv == 1 && !close_requested) {
        eval_rest = rtc() - 9 - stamp;  // rest at boot
        eval_ok = eval_rest > 1800;
        last_eval_rest = eval_rest;
      }
    }
    // Contactors
    if (close_requested && now - close_req_since > 500) {
      if (hv != 3) {
        hv = 3;
        closed_since = now;
      }
    } else if (!close_requested) {
      hv = 1;
      closed_since = 0;
    }
    if (now - last_periodic >= 100) {
      last_periodic = now;
      const bool bal = eval_ok && hv == 3 && now - closed_since >= 1000;
      send(0x297, {0x00, hv, 0xE0, 0x00, 0x00, 0x00, (uint8_t)(0x80 | (hv == 3 ? 0x20 : 0x00)), 0x00});
      send(0x293, {130, (uint8_t)(bal ? 1 : 0), 0, (uint8_t)(bal ? 0x27 : 0x26), 0, 0, 0, 0});
      send(0x173, {0, 0, 0, 0, 0x0E, 0xD8, 0x0E, 0x74});  // 3800 / 3700 mV
      send(0x3AC, {0, 0, 0x01, 0xF4, 0x05, 0xDC, 0x4E, 0x20});
    }
  }
};

struct Rig {
  MgGen1Battery battery;
  FakeBmu bmu;
  uint64_t t = 10000;
  uint64_t last_update = 0;

  Rig() {
    set_millis64(t);
    datalayer.system.status.system_status = ACTIVE;
    datalayer.system.status.inverter_allows_contactor_closing = true;
    battery.setup();
    battery.got_battery_type(0x4C504550);  // MG5 61 kWh
    bmu.rtc_base = 1000000;
    bmu.now = t;
    bmu.rtc_base -= (uint32_t)(t / 1000);
    bmu.boot();
    // The pack has been running for a while: stamp is recent.
    bmu.stamp = bmu.rtc() - 30;
  }

  void run_ms(uint64_t ms) {
    const uint64_t end = t + ms;
    while (t < end) {
      t++;
      set_millis64(t);
      bmu.now = t;
      bmu.tick();
      for (auto& f : bmu.out)
        battery.handle_incoming_can_frame(f);
      bmu.out.clear();
      battery.transmit_can((unsigned long)t);
      std::vector<CAN_frame> sent = get_transmitted_frames();
      clear_transmitted_frames();
      for (auto& f : sent)
        bmu.rx(f);
      for (auto& f : bmu.out)
        battery.handle_incoming_can_frame(f);
      bmu.out.clear();
      if (t - last_update >= 1000) {
        last_update = t;
        battery.update_values();
      }
    }
  }
};

}  // namespace

TEST(MgGen1BalancingTests, ResetLoopEndsInBalancing) {
  Rig rig;
  rig.run_ms(30000);
  ASSERT_EQ(rig.bmu.hv, 3);  // normal operation closes the contactors
  EXPECT_FALSE(rig.battery.is_balancing_active());

  const uint32_t stamp_before = rig.bmu.stamp;
  const int boots_at_start = rig.bmu.boots;
  rig.battery.initiate_balancing();
  rig.run_ms(5000);
  EXPECT_TRUE(rig.battery.is_balancing_active());
  EXPECT_EQ(rig.bmu.hv, 1);  // held open
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);

  // Head start + loop: about 195 + 1800 s from R0, plus the final hold.
  rig.run_ms(5000);
  EXPECT_EQ(rig.bmu.boots, boots_at_start + 1);  // head-start reset done
  const uint32_t R0 = rig.bmu.rtc();

  // During the loop the stamp must only ever be written once (the head-start boot's 120 s).
  rig.run_ms(1000 * 1000);
  EXPECT_TRUE(rig.battery.is_balancing_active());
  EXPECT_EQ(rig.bmu.hv, 1);
  const uint32_t stamp_after_headstart = rig.bmu.stamp;
  EXPECT_NE(stamp_after_headstart, stamp_before);
  EXPECT_LE(stamp_after_headstart, R0 + 195);

  rig.run_ms(1100 * 1000);
  EXPECT_EQ(rig.bmu.stamp, stamp_after_headstart) << "stamp moved during the loop";
  EXPECT_EQ(rig.bmu.hv, 3);
  EXPECT_GT(rig.bmu.last_eval_rest, 1800u);
  EXPECT_TRUE(rig.bmu.eval_ok);

  String html = rig.battery.get_uds_info_html();
  if (const char* dump = getenv("MG_BAL_HTML_DUMP")) {
    FILE* f = fopen(dump, "w");
    if (f) {
      fputs(html.c_str(), f);
      fclose(f);
    }
  }
  EXPECT_NE(std::string(html.c_str()).find("BALANCING"), std::string::npos) << html.c_str();
  EXPECT_TRUE(rig.battery.is_balancing_active());
  EXPECT_EQ(datalayer.battery.status.max_charge_power_W, 0u);

  // Rough boot count: 1 head start, then ~ (1995 - 700) / 100 loop boots.
  EXPECT_GE(rig.bmu.boots - boots_at_start, 12);
  EXPECT_LE(rig.bmu.boots - boots_at_start, 18);

  rig.battery.end_balancing();
  rig.run_ms(3000);
  EXPECT_FALSE(rig.battery.is_balancing_active());
  EXPECT_GT(datalayer.battery.status.max_charge_power_W, 0u);
}

TEST(MgGen1BalancingTests, StopDuringLoopReleasesHold) {
  Rig rig;
  rig.run_ms(30000);
  rig.battery.initiate_balancing();
  rig.run_ms(200 * 1000);
  EXPECT_TRUE(rig.battery.is_balancing_active());
  EXPECT_EQ(rig.bmu.hv, 1);
  rig.battery.end_balancing();
  rig.run_ms(5000);
  EXPECT_FALSE(rig.battery.is_balancing_active());
  EXPECT_EQ(rig.bmu.hv, 3);
  String html = rig.battery.get_uds_info_html();
  EXPECT_NE(std::string(html.c_str()).find("STOPPED"), std::string::npos);
}
