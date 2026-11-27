// Host unit tests for the freeze-protection decision.
// Build & run:  c++ -std=c++17 -Wall esphome/tests/test_freeze_controller.cpp -o /tmp/fztest && /tmp/fztest
#include "../components/pool_control/freeze_controller.h"
#include "../components/pool_control/comms_watchdog.h"

#include <cassert>
#include <cstdio>

using esphome::pool_control::freeze_tick;
using esphome::pool_control::freeze_failsafe;
using esphome::pool_control::temp_sensor_stale;

int main() {
  const int H = 3600;
  const int rot = 5 * 60;   // 5 min phases
  const float thr = 2.0f;
  const float hys = 1.0f;
  const float normal = 14.0f;

  // --- Entry / exit with hysteresis ---
  {
    // Below threshold from inactive -> enters.
    auto d = freeze_tick(1.5f, thr, hys, /*was*/false, 0, rot, normal);
    assert(d.active && d.entered && !d.exited);
    assert(d.forced_flow == 14.0f);

    // Between thr and thr+hys while active -> holds active, no transition.
    d = freeze_tick(2.5f, thr, hys, /*was*/true, 0, rot, normal);
    assert(d.active && !d.entered && !d.exited);

    // Above thr+hys while active -> exits.
    d = freeze_tick(3.5f, thr, hys, /*was*/true, 0, rot, normal);
    assert(!d.active && d.exited && !d.entered);

    // Warm from inactive -> stays inactive, no transition.
    d = freeze_tick(10.0f, thr, hys, /*was*/false, 0, rot, normal);
    assert(!d.active && !d.entered && !d.exited);
  }

  // --- Higher configured freeze targets are honored ---
  {
    auto d = freeze_tick(0.0f, thr, hys, false, 0, rot, /*normal*/66.0f);
    assert(d.forced_flow == 66.0f);
  }

  // --- Rotation phases cycle skimmer -> drain -> spa ---
  {
    // phase 0: pool / skimmer
    auto d = freeze_tick(0.0f, thr, hys, true, 0, rot, normal);
    assert(d.phase == 0 && !d.valve1_spa && !d.valve3_spa && !d.valve2_drain);
    // phase 1: pool / main drain
    d = freeze_tick(0.0f, thr, hys, true, rot, rot, normal);
    assert(d.phase == 1 && !d.valve1_spa && !d.valve3_spa && d.valve2_drain);
    // phase 2: spa (valve1 and valve3 move together)
    d = freeze_tick(0.0f, thr, hys, true, 2 * rot, rot, normal);
    assert(d.phase == 2 && d.valve1_spa && d.valve3_spa);
    // wraps back to phase 0
    d = freeze_tick(0.0f, thr, hys, true, 3 * rot, rot, normal);
    assert(d.phase == 0);
    // arbitrary time of day still lands in a valid phase
    d = freeze_tick(0.0f, thr, hys, true, 13 * H + 7 * 60, rot, normal);
    assert(d.phase >= 0 && d.phase <= 2);
    // valve1 and valve3 always agree (never a spillover state)
    for (int t = 0; t < 24 * H; t += 137) {
      auto r = freeze_tick(0.0f, thr, hys, true, t, rot, normal);
      assert(r.valve1_spa == r.valve3_spa);
    }
  }

  // --- rotate_s <= 0 is safe (pins phase 0) ---
  {
    auto d = freeze_tick(0.0f, thr, hys, true, 12345, 0, normal);
    assert(d.phase == 0);
  }

  // --- Minimum run-on: hold active until BOTH temp clears AND runtime elapsed ---
  {
    const uint32_t minrt = 30u * 60u * 1000u;  // 30 min
    // Warm enough to release, but run-on not satisfied -> stays active.
    auto d = freeze_tick(3.5f, thr, hys, /*was*/true, 0, rot, normal,
                         /*elapsed*/60000u, minrt);
    assert(d.active && !d.exited);
    // Same warmth, run-on satisfied -> now releases.
    d = freeze_tick(3.5f, thr, hys, true, 0, rot, normal, minrt, minrt);
    assert(!d.active && d.exited);
    // Still cold overrides the run-on gate entirely (cold always protects).
    d = freeze_tick(1.0f, thr, hys, true, 0, rot, normal, 0u, minrt);
    assert(d.active && !d.exited);
    // min_runtime 0 (default) == pure hysteresis: warm+active -> exits at once.
    d = freeze_tick(3.5f, thr, hys, true, 0, rot, normal);
    assert(!d.active && d.exited);
  }

  // --- temp_sensor_stale: trips once now-last_seen reaches the window ---
  {
    const uint32_t win = 300000;  // 5 min
    assert(!temp_sensor_stale(/*now*/100000, /*seen*/0, win));   // 100s uptime < 5min grace
    assert(!temp_sensor_stale(299999, 0, win));                  // just under
    assert(temp_sensor_stale(300000, 0, win));                   // never-seen probe trips
    assert(!temp_sensor_stale(1000000, 800000, win));            // fresh (200s ago)
    assert(temp_sensor_stale(1000000, 600000, win));             // 400s ago -> stale

    esphome::pool_control::StalenessLatch latch;
    assert(latch.update(600000, temp_sensor_stale(1000000, 600000, win)));
    assert(latch.update(600000, temp_sensor_stale(1000, 600000, win)));
    assert(!latch.update(1000, temp_sensor_stale(1000, 1000, win)));
  }

  // --- freeze_failsafe: always protects, mirrors a real freeze tick ---
  {
    // Enters protection from inactive regardless of (absent) temperature.
    auto d = freeze_failsafe(thr, hys, /*was*/false, 0, rot, normal);
    assert(d.active && d.entered && d.forced_flow == 14.0f);
    // Rotation still cycles so no loop sits static during a sensor fault.
    auto d0 = freeze_failsafe(thr, hys, true, 0, rot, normal);
    auto d1 = freeze_failsafe(thr, hys, true, rot, rot, normal);
    auto d2 = freeze_failsafe(thr, hys, true, 2 * rot, rot, normal);
    assert(d0.phase == 0 && d1.phase == 1 && d2.phase == 2);
    assert(d2.valve1_spa && d2.valve3_spa);
    // Never spuriously reports an exit (can't leave protection on a dead sensor).
    assert(!d0.exited && !d1.exited && !d2.exited);
  }

  using esphome::pool_control::FreezeFlowController;
  using P = FreezeFlowController::Phase;
  using M = FreezeFlowController::Mode;

  // Start a stopped pump, then converge to 14 GPM on each hydraulic circuit.
  {
    FreezeFlowController c;
    uint32_t t = 1000;
    for (int circuit = 0; circuit < 3; ++circuit) {
      auto o = c.tick(t, true, circuit, true, false, 14, 0, 0, true, 0);
      assert(!o.actuate);  // never trim while valves travel
      t += 40000;
      o = c.tick(t, true, circuit, false, false, 14, 0, 0, true, 0);
      assert(o.actuate && o.mode == M::Flow && o.setpoint == 20);
      t += 30000;
      o = c.tick(t, true, circuit, false, true, 14, 14, 1300, false, 20);
      assert(o.phase == P::Establish && !o.actuate);  // 20 GPM not yet proven
      t += 30000;
      float rpm = 1500.0f + circuit * 200.0f;
      o = c.tick(t, true, circuit, false, true, 14, 20, rpm, false, 20);
      assert(o.phase == P::Hold && o.mode == M::Speed && o.setpoint == rpm);
      float flow = 20;
      while (flow > 14) {
        t += 30000;
        o = c.tick(t, true, circuit, false, true, 14, flow, rpm, false, 20);
        assert(o.mode == M::Speed && o.actuate && o.setpoint < rpm);
        assert(rpm - o.setpoint <= 50);
        rpm = o.setpoint;
        flow -= 1;
      }
      t += 30000;
      o = c.tick(t, true, circuit, false, true, 14, 14, rpm, false, 20);
      assert(o.phase == P::Hold && !o.actuate);
      t += 30000;
    }
    auto o = c.tick(t, false, 2, false, true, 14, 14, 1200, false, 20);
    assert(o.phase == P::Off && !o.actuate);  // release / service yields ownership
  }

  // Reapplying freeze must not overwrite low-flow RPM with a 14 GPM native
  // command (which the pump would silently clamp to 20).
  {
    FreezeFlowController c;
    c.tick(1000, true, 0, false, true, 14, 20, 1500, false, 20);
    c.tick(31000, true, 0, false, true, 14, 20, 1500, false, 20);
    auto o = c.tick(61000, true, 0, false, true, 14, 20, 1500, false, 20);
    assert(o.mode == M::Speed && o.setpoint == 1450);
    o = c.tick(62000, true, 0, false, true, 14, 20, 1450, false, 0);
    assert(!o.actuate);
    o = c.tick(63000, true, 0, false, false, 14, 0, 0, true, 0);
    assert(o.actuate && o.mode == M::Flow && o.setpoint == 20);
  }

  // No-flow recovery is bounded, and rotating valves cannot clear a fault.
  {
    FreezeFlowController c;
    c.tick(1000, true, 0, false, true, 14, 0, 900, true, 0);
    auto o = c.tick(301000, true, 0, false, true, 14, 0, 900, true, 20);
    assert(c.faulted() && o.actuate && o.mode == M::Flow && o.setpoint == 20);
    c.tick(302000, true, 1, true, true, 14, 0, 900, true, 20);
    o = c.tick(342000, true, 1, false, true, 14, 20, 1500, false, 20);
    assert(c.faulted() && !o.actuate);
    o = c.tick(343000, true, 1, false, false, 14, 0, 0, true, 0);
    assert(o.actuate && o.mode == M::Flow && o.setpoint == 20);
  }

  // A pump that never starts must not reset the establishment timeout.
  {
    FreezeFlowController c;
    auto o = c.tick(1000, true, 0, false, false, 14, 0, 0, true, 0);
    assert(o.actuate && o.setpoint == 20);
    for (uint32_t t = 31000; t < 301000; t += 30000) {
      o = c.tick(t, true, 0, false, false, 14, 0, 0, true, 0);
      assert(o.phase == P::Establish && !o.actuate);
    }
    o = c.tick(301000, true, 0, false, false, 14, 0, 0, true, 0);
    assert(c.faulted() && o.actuate && o.mode == M::Flow && o.setpoint == 20);
  }

  // Native-flow targets restore after travel and live target changes.
  {
    FreezeFlowController c;
    auto o = c.tick(1000, true, 0, false, true, 28, 20, 1500, false, 20);
    assert(o.actuate && o.mode == M::Flow && o.setpoint == 28);
    o = c.tick(31000, true, 0, false, true, 28, 28, 1700, false, 20);
    assert(!o.actuate);
    c.tick(32000, true, 1, true, true, 28, 20, 1500, false, 0);
    o = c.tick(72000, true, 1, false, true, 28, 20, 1500, false, 20);
    assert(o.actuate && o.setpoint == 28);
    o = c.tick(73000, true, 1, false, true, 14, 28, 1700, false, 20);
    assert(o.actuate && o.mode == M::Flow && o.setpoint == 20);
  }

  // Recovery trip history survives rotations; the third trip parks at 20 GPM.
  {
    FreezeFlowController c;
    uint32_t t = 1000;
    for (int circuit = 0; circuit < 3; ++circuit) {
      auto o = c.tick(t, true, circuit, false, true, 14, 20, 1500, false, 0);
      assert(o.phase == P::Establish);
      t += 30000;
      o = c.tick(t, true, circuit, false, true, 14, 20, 1500, false, 20);
      assert(o.phase == P::Hold);
      t += 30000;
      c.tick(t, true, circuit, false, true, 14, 0, 1500, true, 20);
      t += 30000;
      o = c.tick(t, true, circuit, false, true, 14, 0, 1500, true, 20);
      if (circuit < 2) {
        assert(o.phase == P::Bump && o.mode == M::Speed);
      } else {
        assert(o.phase == P::Fault && o.mode == M::Flow && o.setpoint == 20);
        assert(c.faulted());
      }
      t += 1000;
    }
  }

  // Unavailable telemetry cannot hand control over to an invalid RPM.
  {
    FreezeFlowController c;
    auto o = c.tick(1000, true, 0, false, false, 14, NAN, NAN, false, 20);
    assert(o.actuate && o.mode == M::Flow && o.setpoint == 20);
    o = c.tick(31000, true, 0, false, true, 14, NAN, NAN, false, 20);
    assert(o.phase == P::Establish && !o.actuate);
  }

  printf("All freeze controller tests passed.\n");
  return 0;
}
