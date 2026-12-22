// Host tests for slab_charge.h (capacity-aware wind/cold pre-charging).
#include "slab_charge.h"

#include <cassert>
#include <cmath>
#include <cstdio>

using namespace lune_touch_charge;

// Light timber-frame upper-floor room, west + north facades, quite exposed.
static Room timber_room() {
  Room r{};
  r.area_m2 = 20.0f;
  r.ua_w_per_k = 30.0f;            // leaky envelope: fine when calm, short in a storm
  r.floor_r_m2k_per_w = 0.10f;     // parquet over screed
  r.c_slab_kwh_per_k = 0.20f;      // thin screed — little storage
  r.exterior_walls = 1 | 8;        // N + W
  r.wind_exposure = 0.9f;
  r.solar_gain = 0.4f;
  r.setpoint_c = 22.0f;
  return r;
}

// Same room in heavy masonry/concrete, sheltered.
static Room concrete_room() {
  Room r = timber_room();
  r.ua_w_per_k = 25.0f;
  r.floor_r_m2k_per_w = 0.02f;     // tiles on concrete
  r.c_slab_kwh_per_k = 1.2f;
  r.wind_exposure = 0.2f;
  return r;
}

// 24 h: sunny calm day (h0–h9), then a cold westerly storm (h10–h17), then calm.
static void storm_day(Hour h[24]) {
  for (int i = 0; i < 24; i++) {
    h[i] = Hour{};
    if (i < 10) {
      h[i].temp_c = 2.0f;
      h[i].wind_ms = 2.0f;
      h[i].wind_dir_deg = 270.0f;
      h[i].shortwave_wm2 = (i >= 2 && i <= 8) ? 450.0f : 0.0f;
    } else if (i < 18) {
      h[i].temp_c = -8.0f;
      h[i].wind_ms = 14.0f;
      h[i].wind_dir_deg = 270.0f;  // straight onto the west wall
    } else {
      h[i].temp_c = 0.0f;
      h[i].wind_ms = 3.0f;
      h[i].wind_dir_deg = 270.0f;
    }
  }
}

int main() {
  Params p{};

  // Wind alignment: head-on west wall = 1, wind from the east on a west/north room = 0.
  assert(std::fabs(wind_alignment(8, 270.0f) - 1.0f) < 0.01f);
  assert(wind_alignment(1 | 8, 90.0f) < 0.01f);
  assert(wind_alignment(0, 270.0f) == 0.0f);
  // A learned exposure above the presets' 1: exposure × WIND_LOSS_FACTOR is the extra loss
  // at 10 m/s head-on, so 1.0 learned (exposure 1/0.6) doubles it; capped at WIND_EXPOSURE_MAX.
  {
    Params p{};
    Room r{};
    r.area_m2 = 20.0f;
    r.setpoint_c = 22.0f;
    r.ua_w_per_k = 20.0f;
    r.exterior_walls = 8;
    r.solar_gain = 0.0f;
    Hour h{};
    h.temp_c = 2.0f;
    h.wind_ms = 10.0f;
    h.wind_dir_deg = 270.0f;
    r.wind_exposure = 1.0f / WIND_LOSS_FACTOR;
    assert(std::fabs(hour_loss_w(h, r, p) - 2.0f * 400.0f) < 1.0f);
    r.wind_exposure = 20.0f;
    assert(std::fabs(hour_loss_w(h, r, p) - (1.0f + WIND_LOSS_FACTOR * WIND_EXPOSURE_MAX) * 400.0f) < 1.0f);
  }

  // Wind raises loss; sun lowers it.
  {
    Room r = timber_room();
    Hour calm{-8.0f, 0.0f, 270.0f, 0.0f};
    Hour storm{-8.0f, 14.0f, 270.0f, 0.0f};
    Hour sunny{-8.0f, 0.0f, 270.0f, 600.0f};
    assert(hour_loss_w(storm, r, p) > hour_loss_w(calm, r, p) * 1.5f);
    assert(hour_loss_w(sunny, r, p) < hour_loss_w(calm, r, p));
  }

  // Timber room: the storm exceeds floor capacity → an episode with charging
  // planned before it, starting while the sun still keeps the room warm.
  {
    Hour h[24];
    storm_day(h);
    Room r = timber_room();
    const Decision d = plan(h, 24, 0, r, p);
    assert(d.episode);
    assert(d.peak_loss_w > d.floor_capacity_w);
    assert(d.episode_in_h == 10);
    assert(d.episode_end_in_h == 18);
    assert(d.store_c > 0.0f && d.store_c <= p.max_store_c + 1e-4f);
    assert(d.start_in_h < d.episode_in_h);  // charge before the storm
    // At hour 0 it is too early; a few hours before the storm it is time.
    const Decision later = plan(h, 24, static_cast<size_t>(std::max<int>(0, d.start_in_h)), r, p);
    assert(later.charge_now);
    std::printf("timber: cap %.0f W, peak %.0f W, deficit %.2f kWh, store %.2f C, "
                "charge %.0f h, start in %d h, insufficient %d\n",
                d.floor_capacity_w, d.peak_loss_w, d.deficit_kwh, d.store_c, d.charge_hours,
                d.start_in_h, d.insufficient ? 1 : 0);
  }

  // A slower floor starts charging earlier: the margin is its response time.
  {
    Hour h[24];
    storm_day(h);
    Room r = timber_room();
    r.floor_lag_h = 1.0f;
    const Decision base = plan(h, 24, 0, r, p);
    assert(base.start_in_h == plan(h, 24, 0, timber_room(), p).start_in_h);  // = default margin
    r.floor_lag_h = 3.0f;
    const Decision slow = plan(h, 24, 0, r, p);
    assert(slow.start_in_h == base.start_in_h - 2);
  }

  // Concrete, sheltered room: the same storm stays within floor capacity.
  {
    Hour h[24];
    storm_day(h);
    const Decision d = plan(h, 24, 0, concrete_room(), p);
    assert(!d.episode);
    assert(!d.charge_now);
  }

  // Wind from the east (onto no exterior wall) → no wind boost → no episode.
  {
    Hour h[24];
    storm_day(h);
    for (int i = 0; i < 24; i++) h[i].wind_dir_deg = 90.0f;
    Room r = timber_room();
    r.ua_w_per_k = 25.0f;
    const Decision d = plan(h, 24, 0, r, p);
    assert(!d.episode);
  }

  // Inside the episode itself charging stays on until it ends.
  {
    Hour h[24];
    storm_day(h);
    const Decision d = plan(h, 24, 12, timber_room(), p);
    assert(d.episode && d.charge_now);
    assert(d.episode_in_h == 0 && d.episode_end_in_h == 6);
  }

  // Missing data → no decision.
  {
    Hour h[24];
    storm_day(h);
    Room r = timber_room();
    r.ua_w_per_k = 0.0f;
    assert(!plan(h, 24, 0, r, p).episode);
    assert(!plan(nullptr, 24, 0, timber_room(), p).episode);
  }

  // 22 Dec 2026: mild (7 C) with wind rising from 3 to 10 m/s in the evening, a wind-exposed
  // room with a learned exposure. Its calm-hour loss is close to what the floor can deliver, so
  // the walk-back used to run over the whole horizon: charge ~24 h ahead. No charge may start
  // earlier than max_charge_h + floor response time (here 6 + 4 h), never a day ahead.
  {
    Hour h[48];
    for (int i = 0; i < 48; i++) {
      h[i] = Hour{};
      h[i].temp_c = 7.0f;
      h[i].wind_ms = i < 30 ? 3.0f : 10.0f;
      h[i].wind_dir_deg = 270.0f;
    }
    Room r = timber_room();
    r.exterior_walls = 8;
    r.ua_w_per_k = 34.5f;
    r.wind_exposure = 2.5f;
    r.solar_gain = 0.0f;
    r.floor_lag_h = 4.0f;
    r.c_slab_kwh_per_k = 1.0f;  // a heavier slab: storing 1.5 K needs far more spare power than the calm hours give
    Params q{};
    const Decision d = plan(h, 48, 12, r, q);
    assert(d.episode);
    assert(d.charge_hours <= q.max_charge_h + 0.01f);
    assert(d.start_in_h >= d.episode_in_h - static_cast<int>(q.max_charge_h) - 4 - 1);
    assert(d.episode_in_h - d.start_in_h <= 11);
    assert(d.onset_in_h >= 0 && d.onset_in_h <= d.episode_in_h);
    assert(d.start_in_h <= d.onset_in_h);
    // What the capped hours cannot store is not planned.
    assert(d.store_c <= q.max_store_c + 0.001f);
    Params wide = q;
    wide.max_charge_h = 24.0f;  // the old behaviour: a far longer lead
    const Decision old = plan(h, 48, 12, r, wide);
    assert(old.charge_hours > d.charge_hours);
    std::printf("mild: lead %d h (was %d h), store %.2f (was %.2f), insufficient %d\n",
                d.episode_in_h - d.start_in_h, old.episode_in_h - old.start_in_h, d.store_c, old.store_c,
                d.insufficient);
  }

  // The wind builds over 4 h (3 -> 10 m/s) before the shortfall: the floor must be warm when
  // the climb starts, not when the loss has passed the capacity.
  {
    Hour h[48];
    for (int i = 0; i < 48; i++) {
      h[i] = Hour{};
      h[i].temp_c = 7.0f;
      h[i].wind_dir_deg = 270.0f;
      h[i].wind_ms = i < 30 ? 3.0f : (i < 34 ? 3.0f + 2.0f * float(i - 29) : 10.0f);
    }
    Room r = timber_room();
    r.exterior_walls = 8;
    r.ua_w_per_k = 34.5f;
    r.wind_exposure = 2.5f;
    r.solar_gain = 0.0f;
    r.floor_lag_h = 2.0f;
    r.c_slab_kwh_per_k = 0.3f;
    const Decision d = plan(h, 48, 12, r, Params{});
    assert(d.episode && d.onset_in_h < d.episode_in_h);
    assert(d.onset_in_h == 30 - 12 - 0 || d.onset_in_h == 29 - 12);  // the first rising hour
    assert(d.start_in_h <= d.onset_in_h - 2);
  }

  // 23 Dec 2026: a room 1.3 K above its target (24.3 against 23.0) carries the heat it needs;
  // the same room at its setpoint still gets the charge.
  {
    Hour h[48];
    for (int i = 0; i < 48; i++) {
      h[i] = Hour{};
      h[i].temp_c = 7.0f;
      h[i].wind_dir_deg = 270.0f;
      h[i].wind_ms = i < 30 ? 3.0f : 10.0f;
    }
    Room r = timber_room();
    r.exterior_walls = 8;
    r.ua_w_per_k = 34.5f;
    r.wind_exposure = 2.5f;
    r.solar_gain = 0.0f;
    r.setpoint_c = 23.0f;
    r.c_slab_kwh_per_k = 1.0f;
    Params q{};
    r.temp_c = 23.0f;
    const Decision at = plan(h, 48, 12, r, q);
    assert(at.episode && at.deficit_kwh > 1.0f);
    r.temp_c = 24.3f;  // 1.8 K above the band floor x 1 kWh/K
    const Decision above = plan(h, 48, 12, r, q);
    assert(above.deficit_kwh < at.deficit_kwh - 1.2f);
    r.c_slab_kwh_per_k = 4.0f;  // buffer covers the whole deficit
    assert(!plan(h, 48, 12, r, q).episode);
  }

  // 23 Dec 2026: wind 3 -> 10 m/s while the outdoor temperature rises 4 -> 8 C and the wind
  // turns south -> west. hour_loss_w must follow each hour's own temperature, speed and direction:
  // the warmer air takes part of the wind's extra loss back.
  {
    Params q{};
    Room r{};
    r.area_m2 = 20.0f;
    r.setpoint_c = 23.0f;
    r.ua_w_per_k = 30.0f;
    r.exterior_walls = 4 | 8;  // S + W facade
    r.solar_gain = 0.0f;
    Hour now{}, peak{};
    now.temp_c = 4.0f;  now.wind_ms = 3.0f;  now.wind_dir_deg = 180.0f;
    peak.temp_c = 8.0f; peak.wind_ms = 10.0f; peak.wind_dir_deg = 270.0f;
    const float exposures[3] = {1.0f, 2.0f, WIND_EXPOSURE_MAX};
    for (float e : exposures) {
      r.wind_exposure = e;
      const float l0 = hour_loss_w(now, r, q), l1 = hour_loss_w(peak, r, q);
      // by hand: UA dT (1 + 0.6 e v/10), alignment 1 on both hours (S wall, then W wall)
      const float h0 = 30.0f * 19.0f * (1.0f + 0.6f * e * 0.3f);
      const float h1 = 30.0f * 15.0f * (1.0f + 0.6f * e * 1.0f);
      assert(std::fabs(l0 - h0) < 0.5f && std::fabs(l1 - h1) < 0.5f);
      std::printf("wind 3->10, T 4->8, exposure %.2f: loss %.0f -> %.0f W (%+.0f %%)\n", e, l0, l1,
                  100.0f * (l1 / l0 - 1.0f));
    }
    // the same wind with the temperature held at 4 C would be higher by dT: 19 vs 15 K
    Hour cold = peak;
    cold.temp_c = 4.0f;
    r.wind_exposure = 1.0f;
    assert(hour_loss_w(cold, r, q) > hour_loss_w(peak, r, q) * 1.2f);
  }

  // 23 Dec 2026, Stue Repo (group of 2 loops, 49 m2, floor R 0.08): with the group's UA counted twice
  // (153.8 W/K) calm 5 C air is a permanent deficit; with the room's 76.9 W/K there is none.
  {
    Hour h[48];
    for (int i = 0; i < 48; i++) {
      h[i] = Hour{};
      h[i].temp_c = 5.0f;
      h[i].wind_ms = 3.0f;
      h[i].wind_dir_deg = 270.0f;
    }
    Room r{};
    r.area_m2 = 49.0f;
    r.setpoint_c = 23.0f;
    r.floor_r_m2k_per_w = 0.08f;
    r.exterior_walls = 8;
    r.wind_exposure = 0.12f;
    r.solar_gain = 0.0f;
    r.ua_w_per_k = 153.8f;
    assert(plan(h, 48, 0, r, Params{}).episode);
    r.ua_w_per_k = 76.9f;
    assert(!plan(h, 48, 0, r, Params{}).episode);
  }

  std::puts("slab_charge: all assertions passed");
  return 0;
}
