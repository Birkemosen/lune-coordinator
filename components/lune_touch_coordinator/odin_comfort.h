// =============================================================================
// Odin comfort lift — temporary raise of Odin 2.0's comfort schedule
// (pure C++, host-testable)
// =============================================================================
// When Odin 2.0 drives the heat pump (Asgard in "Heat Flow Temperature" mode),
// Asgard's virtual-thermostat target is not what decides heating: Odin plans
// from its own comfort schedule (`sched_ui`: a repeating 24 h profile of blocks
// {h, sp, min, max}, band = [sp+min, sp+max]). The MPC-correct way for Touch to
// ask for extra heat (slab charge before a storm, a room that lags) is to shift
// that band up for the hours concerned. Odin then decides *when* to heat within
// its price/COP plan — the room temperature it learns from stays honest.
//
// Odin has no dated exceptions, so Touch:
//   1. keeps the user's own profile,
//   2. writes a lifted copy while a lift is wanted,
//   3. writes the user's profile back when it is not,
//   4. steps back (never overwrites) when someone edits the schedule in Odin's UI.
//
// See docs/house_balancing_and_weather.md §7.
// =============================================================================

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace lune_touch_odin {

static constexpr size_t MAX_BLOCKS = 24;

struct Block {
  uint8_t h = 0;
  float sp = 21.0f;
  float min = -0.5f;
  float max = 1.5f;
};

struct Profile {
  Block blocks[MAX_BLOCKS]{};
  uint8_t count = 0;
};

/// A lift of the comfort band for a run of wall-clock hours (wraps midnight).
struct Lift {
  uint8_t start_hour = 0;  ///< Local hour the lift begins (0–23)
  uint8_t hours = 0;       ///< Number of hours lifted (0 = none, max 23)
  float lift_c = 0.0f;     ///< Band shift (°C)
  /// Share of the lift that moves the setpoint, and so the band's floor; the rest
  /// only raises the band's top. 1 = the whole band moves (Odin must heat); less lets
  /// Odin heat more but choose when (floor_share_for).
  float floor_share = 1.0f;
  /// Wall-clock hours inside the window left as they are (bit h = hour h): the
  /// dearest ones, so Odin is not asked to heat then (skip_dearest).
  uint32_t skip_mask = 0;
  /// Runtime only (never stored in the owner state): when windows of different size
  /// were merged, the lift and its floor part per wall-clock hour in tenths of °C; 0 =
  /// the hour is not lifted (a gap between the windows). Unused when `per_hour` is false.
  bool per_hour = false;
  uint8_t hour_lift_dc[24]{};
  uint8_t hour_floor_dc[24]{};
  bool active() const { return hours > 0 && lift_c > 0.0f; }
};

// ---------------------------------------------------------------------------
// Parse / format
// ---------------------------------------------------------------------------

namespace detail {
inline const char *skip_ws(const char *p) {
  while (p != nullptr && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
    ++p;
  return p;
}

/// Read the number after `"key":` inside [obj, end). Accepts quoted numbers.
inline bool read_field(const char *obj, const char *end, const char *key, float *out) {
  char pattern[16];
  std::snprintf(pattern, sizeof(pattern), "\"%s\"", key);
  const size_t plen = std::strlen(pattern);
  for (const char *p = obj; p + plen <= end; ++p) {
    if (std::strncmp(p, pattern, plen) != 0)
      continue;
    const char *q = skip_ws(p + plen);
    if (q >= end || *q != ':')
      continue;
    q = skip_ws(q + 1);
    if (q < end && *q == '"')
      ++q;
    char *num_end = nullptr;
    const float v = std::strtof(q, &num_end);
    if (num_end == q || num_end > end || !std::isfinite(v))
      return false;
    *out = v;
    return true;
  }
  return false;
}
}  // namespace detail

/// Parse Odin's `sched_ui` JSON array (as stored, i.e. the decoded string).
/// Blocks are sorted by hour; duplicate hours or out-of-range values fail.
inline bool parse_profile(const char *json, Profile *out) {
  if (json == nullptr || out == nullptr)
    return false;
  Profile p{};
  const char *c = detail::skip_ws(json);
  if (*c != '[')
    return false;
  ++c;
  while (true) {
    c = detail::skip_ws(c);
    if (*c == ']')
      break;
    if (*c == ',') {
      ++c;
      continue;
    }
    if (*c != '{')
      return false;
    const char *end = std::strchr(c, '}');
    if (end == nullptr || p.count >= MAX_BLOCKS)
      return false;
    float h = NAN, sp = NAN, mn = NAN, mx = NAN;
    if (!detail::read_field(c, end, "h", &h) || !detail::read_field(c, end, "sp", &sp) ||
        !detail::read_field(c, end, "min", &mn) || !detail::read_field(c, end, "max", &mx))
      return false;
    if (h < 0.0f || h > 23.0f || sp < 5.0f || sp > 35.0f)
      return false;
    Block &b = p.blocks[p.count++];
    b.h = static_cast<uint8_t>(std::lround(h));
    b.sp = sp;
    b.min = mn;
    b.max = mx;
    c = end + 1;
  }
  if (p.count == 0)
    return false;
  std::sort(p.blocks, p.blocks + p.count, [](const Block &a, const Block &b) { return a.h < b.h; });
  for (uint8_t i = 1; i < p.count; i++)
    if (p.blocks[i].h == p.blocks[i - 1].h)
      return false;
  *out = p;
  return true;
}

/// Format like Odin's UI does: first block at h=0, numbers without noise.
inline size_t format_profile(const Profile &p, char *out, size_t cap) {
  if (out == nullptr || cap < 3)
    return 0;
  size_t off = 0;
  auto put = [&](const char *s) {
    const size_t n = std::strlen(s);
    if (off + n >= cap)
      return false;
    std::memcpy(out + off, s, n);
    off += n;
    out[off] = '\0';
    return true;
  };
  auto num = [](float v, char *buf, size_t len) {
    const float r = std::round(v * 100.0f) / 100.0f;
    std::snprintf(buf, len, "%.2f", static_cast<double>(r));
    // Trim trailing zeros / dot: 21.50 → 21.5, 22.00 → 22, -0.00 → 0
    char *dot = std::strchr(buf, '.');
    if (dot != nullptr) {
      char *e = buf + std::strlen(buf) - 1;
      while (e > dot && *e == '0')
        *e-- = '\0';
      if (e == dot)
        *e = '\0';
    }
    if (std::strcmp(buf, "-0") == 0)
      std::strcpy(buf, "0");
  };
  out[0] = '\0';
  if (!put("["))
    return 0;
  for (uint8_t i = 0; i < p.count; i++) {
    char sp[16], mn[16], mx[16], item[96];
    num(p.blocks[i].sp, sp, sizeof(sp));
    num(p.blocks[i].min, mn, sizeof(mn));
    num(p.blocks[i].max, mx, sizeof(mx));
    std::snprintf(item, sizeof(item), "%s{\"h\":%u,\"sp\":%s,\"min\":%s,\"max\":%s}",
                  i == 0 ? "" : ",", static_cast<unsigned>(p.blocks[i].h), sp, mn, mx);
    if (!put(item))
      return 0;
  }
  if (!put("]"))
    return 0;
  return off;
}

inline bool same_block_values(const Block &a, const Block &b, float tol = 0.02f) {
  return std::fabs(a.sp - b.sp) <= tol && std::fabs(a.min - b.min) <= tol &&
         std::fabs(a.max - b.max) <= tol;
}

/// The block in effect at `hour` (the last block wraps past midnight).
inline Block block_at(const Profile &p, uint8_t hour) {
  if (p.count == 0)
    return Block{};
  Block found = p.blocks[p.count - 1];
  for (uint8_t i = 0; i < p.count; i++)
    if (p.blocks[i].h <= hour)
      found = p.blocks[i];
  return found;
}

/// Equal as hourly bands (block boundaries may differ).
inline bool equivalent(const Profile &a, const Profile &b, float tol = 0.02f) {
  if (a.count == 0 || b.count == 0)
    return a.count == b.count;
  for (uint8_t h = 0; h < 24; h++)
    if (!same_block_values(block_at(a, h), block_at(b, h), tol))
      return false;
  return true;
}

inline bool hour_in_lift(const Lift &lift, uint8_t hour) {
  if (!lift.active() || ((lift.skip_mask >> (hour % 24)) & 1U) != 0)
    return false;
  const uint8_t rel = static_cast<uint8_t>((hour + 24 - lift.start_hour) % 24);
  if (rel >= lift.hours)
    return false;
  return !lift.per_hour || lift.hour_lift_dc[hour % 24] > 0;
}

/// The band shift of one wall-clock hour (0 outside the lift) and the part of it that
/// moves the band's floor.
inline float lift_at(const Lift &lift, uint8_t hour) {
  if (!hour_in_lift(lift, hour))
    return 0.0f;
  return lift.per_hour ? lift.hour_lift_dc[hour % 24] / 10.0f : lift.lift_c;
}
inline float floor_at(const Lift &lift, uint8_t hour) {
  if (!hour_in_lift(lift, hour))
    return 0.0f;
  if (lift.per_hour)
    return lift.hour_floor_dc[hour % 24] / 10.0f;
  return lift.lift_c * std::clamp(lift.floor_share, 0.0f, 1.0f);
}

/// Wall-clock hours a lift covers (bit h = hour h), skipped hours excluded.
inline uint32_t lift_hours_mask(const Lift &lift) {
  uint32_t m = 0;
  for (uint8_t h = 0; h < 24; h++)
    if (hour_in_lift(lift, h))
      m |= 1UL << h;
  return m;
}

/// Why an hour is lifted, per wall-clock hour (bit h): one mask per source, so the
/// plan can tell a weather preload from a slab charge or a lagging room hour by hour.
struct LiftSources {
  uint32_t charge = 0;
  uint32_t lag = 0;
  uint32_t preload = 0;
  /// Bits for hour h: 1 = slab charge, 2 = room lag, 4 = weather preload.
  uint8_t at(uint8_t h) const {
    return static_cast<uint8_t>(((charge >> h) & 1U) | (((lag >> h) & 1U) << 1) | (((preload >> h) & 1U) << 2));
  }
};

/// The user's profile with the band's top raised by `lift.lift_c` in the lifted
/// hours and its floor (the setpoint) by `floor_share` of that. Expanded per hour and
/// re-compacted, so it always has a block at h=0.
inline Profile apply_lift(const Profile &user, const Lift &lift) {
  Block hourly[24];
  for (uint8_t h = 0; h < 24; h++) {
    hourly[h] = block_at(user, h);
    hourly[h].h = h;
    if (hour_in_lift(lift, h)) {
      const float lift_c = lift_at(lift, h);
      const float floor_c = floor_at(lift, h);
      hourly[h].sp = std::round((hourly[h].sp + floor_c) * 10.0f) / 10.0f;
      hourly[h].max = std::round((hourly[h].max + lift_c - floor_c) * 10.0f) / 10.0f;
    }
  }
  Profile out{};
  for (uint8_t h = 0; h < 24; h++) {
    if (out.count > 0 && same_block_values(out.blocks[out.count - 1], hourly[h]))
      continue;
    out.blocks[out.count++] = hourly[h];
  }
  return out;
}

// ---------------------------------------------------------------------------
// Setpoint sync: Odin's comfort setpoint = Touch's house target
// ---------------------------------------------------------------------------
// Odin regulates the house temperature Touch sends it, but against its own
// schedule setpoint. Rooms set their targets in one place (V6/Touch); the house
// target is their weighted mean. With sync on, every block gets that setpoint
// and a symmetric band, so Odin aims where the rooms ask and may only move
// within ±band for price. A lift (wind, a lagging room) still goes on top.

struct Sync {
  bool on = false;
  float sp = 21.0f;      ///< House target (°C), rounded to 0.1 when applied
  float below_c = 0.5f;  ///< Band below the setpoint: [sp - below, sp + above]
  float above_c = 0.5f;  ///< Band above the setpoint (may differ: e.g. -0.5 / +1.0)
};

inline bool sync_changed(const Sync &a, const Sync &b) {
  if (a.on != b.on)
    return true;
  if (!a.on)
    return false;
  return std::fabs(a.sp - b.sp) >= 0.1f - 1e-4f || std::fabs(a.below_c - b.below_c) >= 0.05f ||
         std::fabs(a.above_c - b.above_c) >= 0.05f;
}

inline Profile apply_sync(const Profile &user, const Sync &s) {
  if (!s.on)
    return user;
  Profile out{};
  out.count = 1;
  out.blocks[0].h = 0;
  out.blocks[0].sp = std::round(s.sp * 10.0f) / 10.0f;
  out.blocks[0].min = -std::fabs(s.below_c);
  out.blocks[0].max = std::fabs(s.above_c);
  (void) user;   // the user's hour blocks are replaced: one band all day
  return out;
}

// ---------------------------------------------------------------------------
// How much and when
// ---------------------------------------------------------------------------

struct LiftParams {
  float max_lift_c = 1.5f;  ///< Never shift Odin's band more than this
  float min_lift_c = 0.3f;  ///< Below this a lift is not worth a schedule write
  uint8_t max_hours = 23;   ///< A lift must never cover the whole day
};

/// House-level band shift needed to store `deficit_kwh` in a house whose
/// thermal mass Odin estimates as `thermal_mass_kwh_per_k` (kWh/K).
inline float lift_for_energy(float deficit_kwh, float thermal_mass_kwh_per_k, const LiftParams &p) {
  if (!(deficit_kwh > 0.0f) || !(thermal_mass_kwh_per_k > 0.5f))
    return 0.0f;
  return std::min(p.max_lift_c, deficit_kwh / thermal_mass_kwh_per_k);
}

/// Merge two hour windows given relative to now (start_in_h, end_in_h) into
/// one lift anchored at wall-clock `now_hour`.
inline Lift make_lift(uint8_t now_hour, int start_in_h, int end_in_h, float lift_c,
                      const LiftParams &p) {
  Lift l{};
  if (!(lift_c >= p.min_lift_c) || end_in_h <= 0)
    return l;
  const int start = std::max(0, start_in_h);
  int hours = end_in_h - start;
  if (hours <= 0)
    return l;
  hours = std::min<int>(hours, p.max_hours);
  l.start_hour = static_cast<uint8_t>((now_hour + start) % 24);
  l.hours = static_cast<uint8_t>(hours);
  l.lift_c = std::round(std::min(lift_c, p.max_lift_c) * 10.0f) / 10.0f;
  return l;
}

/// Lift window for a room that lags: from the next hour, for the room's floor lag
/// (1–4 h) plus 2 h, so 3–6 h. Odin then always has at least an hour to plan and
/// may heat in the cheapest hour that still reaches the room; a floor answers 1–3 h
/// after heat goes in, so a band raised only for now and the next hour was too
/// late to reach and left Odin no choice of hour.
//
/// When only part of the house lags (floor_share < 1) the band's top opens for
/// LAG_CHOICE_H hours instead, so Odin can pick cheap hours across a price swing.
static constexpr int LAG_LEAD_IN_H = 1;
static constexpr int LAG_EXTRA_H = 2;
static constexpr int LAG_CHOICE_H = 8;
inline int lag_end_in_h(uint8_t floor_lag_h, float floor_share = 1.0f) {
  const int lag = floor_lag_h == 0 ? 2 : std::min<int>(std::max<int>(floor_lag_h, 1), 4);
  const int end = LAG_LEAD_IN_H + lag + LAG_EXTRA_H;
  return floor_share < 1.0f ? std::max(end, LAG_LEAD_IN_H + LAG_CHOICE_H) : end;
}
/// `lead_in_h` 0 starts the window this hour (a cold room's call: ColdRoomCall).
inline Lift lag_lift(uint8_t now_hour, float lift_c, uint8_t floor_lag_h, const LiftParams &p,
                     float floor_share = 1.0f, int lead_in_h = LAG_LEAD_IN_H) {
  const int lead = std::clamp(lead_in_h, 0, LAG_LEAD_IN_H);
  Lift l = make_lift(now_hour, lead, lag_end_in_h(floor_lag_h, floor_share), lift_c, p);
  if (l.active())
    l.floor_share = floor_share;
  return l;
}

/// Lift window for a weather preload (wind or cold ahead): from `start_in_h` (when the
/// first room starts charging, a lead before its wind) through the hour after the
/// forecast peak, at least PRELOAD_MIN_H hours. V6 raises the room's setpoint ahead of
/// the peak; without this the heat source never hears of it and the room only gets
/// what the house would have had anyway. A start ahead lets Odin plan the charge.
static constexpr int PRELOAD_MIN_H = 3;
inline Lift preload_lift(uint8_t now_hour, float lift_c, int peak_in_h, const LiftParams &p,
                         float floor_share = 1.0f, int start_in_h = 0) {
  if (peak_in_h < 0)
    return Lift{};
  const int start = std::clamp(start_in_h, 0, std::max(0, peak_in_h));
  Lift l = make_lift(now_hour, start, std::max(peak_in_h + 2, start + PRELOAD_MIN_H), lift_c, p);
  if (l.active())
    l.floor_share = floor_share;
  return l;
}

// ---------------------------------------------------------------------------
// Weather preload as a rolling judgement (23 Dec 2026)
// ---------------------------------------------------------------------------
// Preload is judged every 30 minutes: where will each room be in at most PRELOAD_HORIZON_H
// hours, from the temperature it has now, under the forecast weather and the plan without a
// lift (RoomOutlook.expected)? Only a room that would leave its comfort band in that time
// calls for a lift of Odin's band, starting a thermal lead before it does, so a floor is warm
// when a sudden wind starts. A room inside its band asks for nothing and is judged again in
// 30 minutes. Without a fresh forecast a room asks for nothing. A preload by rooms that are
// under PRELOAD_MIN_AREA_SHARE of the house's floor area together does not raise Odin's band
// (V6 still raises their setpoints). The lift is held until the forecast has stayed inside
// the band for two judgements in a row, or the weather peak has passed.
inline float floor_share_for(float lagging_share);
static constexpr int PRELOAD_HORIZON_H = 6;
static constexpr float PRELOAD_MIN_AREA_SHARE = 0.15f;
static constexpr uint32_t PRELOAD_JUDGE_MS = 30UL * 60UL * 1000UL;
static constexpr int PRELOAD_QUIET_RELEASE = 2;

struct PreloadNeed {
  bool needed = false;
  float lift_c = 0.0f;
  int start_in_h = 0;
  int end_in_h = 0;
};

/// One room: `expected[k]` is its temperature at the end of hour k from now (NAN unknown),
/// `lead_h` the room's thermal lead (active_thermal_lead_h), `peak_in_h` the weather peak and
/// `planned_offset_c` the setpoint offset V6 plans for the room. Needed when the forecast
/// goes below target − band within the horizon.
inline PreloadNeed judge_preload_room(const float *expected, int n, float target_c, float band_c, int lead_h,
                                      int peak_in_h, float planned_offset_c, const LiftParams &p) {
  PreloadNeed r{};
  if (expected == nullptr || n <= 0 || !std::isfinite(target_c) || peak_in_h < 0)
    return r;
  const int horizon = std::min(n, PRELOAD_HORIZON_H);
  const float floor_c = target_c - band_c;
  int first = -1, last = -1;
  float lowest = INFINITY;
  for (int k = 0; k < horizon; k++) {
    if (!std::isfinite(expected[k]))
      return PreloadNeed{};   // a forecast with a hole is no forecast
    if (expected[k] < floor_c) {
      if (first < 0)
        first = k;
      last = k;
      lowest = std::min(lowest, expected[k]);
    }
  }
  if (first < 0)
    return r;
  const float lack = floor_c - lowest;
  const float size = std::min(lack, std::max(planned_offset_c, p.min_lift_c));
  if (!(size >= p.min_lift_c * 0.999f))
    return r;
  r.needed = true;
  r.lift_c = std::min(size, p.max_lift_c);
  r.start_in_h = std::max(0, first - std::max(0, lead_h));
  r.end_in_h = std::max(last + 2, r.start_in_h + PRELOAD_MIN_H);
  return r;
}

/// The preload lift as judged every PRELOAD_JUDGE_MS and held in between.
struct RollingPreload {
  Lift lift{};
  int quiet = 0;
  bool judged = false;
  uint32_t judged_ms = 0;
  bool due(uint32_t now_ms) const { return !judged || now_ms - judged_ms >= PRELOAD_JUDGE_MS; }
  /// `need` is the union over the rooms that call for a lift (window from the earliest start
  /// to the latest end, the largest size) and `area_share` their floor area share of the
  /// house; `planned` is whether any room still plans a preload (the peak has not passed).
  void judge(uint8_t now_hour, uint32_t now_ms, const PreloadNeed &need, float area_share, bool planned,
             const LiftParams &p) {
    judged = true;
    judged_ms = now_ms;
    const bool asks = need.needed && std::isfinite(area_share) && area_share >= PRELOAD_MIN_AREA_SHARE;
    if (asks) {
      quiet = 0;
      lift = make_lift(now_hour, need.start_in_h, need.end_in_h, need.lift_c, p);
      if (lift.active())
        lift.floor_share = floor_share_for(area_share);
      return;
    }
    if (!planned || !lift.active() || ++quiet >= PRELOAD_QUIET_RELEASE) {
      lift = Lift{};
      quiet = 0;
      return;
    }
    // Held: the same size and floor part from now, for the minimum window.
    Lift held = make_lift(now_hour, 0, PRELOAD_MIN_H, lift.lift_c, p);
    if (held.active())
      held.floor_share = lift.floor_share;
    lift = held;
  }
};

/// One lift covering both. Windows that overlap or touch become one window; windows
/// that are apart stay apart: the hours between them are not lifted, and each keeps its
/// own size (23 Dec 2026: a 0.8 K lag lift at 10–17 and a 0.3 K preload at 01–05 were one
/// 19 h window at 0.8 K, heating the house through the afternoon and evening for a wind
/// at night). Where they overlap the larger lift and the larger floor part win: a preload
/// that opens only the top by 1.5 K and a call that moves the floor 1.3 K give a 1.5 K lift
/// whose floor moves 1.3 K, not 1.5 K. The result carries a per-hour table (Lift::per_hour)
/// and a window from the first start to the last end.
inline Lift merge_lifts(uint8_t now_hour, const Lift &a, const Lift &b, const LiftParams &p) {
  if (!a.active())
    return b;
  if (!b.active())
    return a;
  const int sa = static_cast<int>((a.start_hour + 24 - now_hour) % 24);
  const int sb = static_cast<int>((b.start_hour + 24 - now_hour) % 24);
  Lift l = make_lift(now_hour, std::min(sa, sb), std::max(sa + a.hours, sb + b.hours),
                     std::max(a.lift_c, b.lift_c), p);
  if (!l.active())
    return l;
  l.per_hour = true;
  float top_c = 0.0f, top_floor_c = 0.0f;
  for (uint8_t h = 0; h < 24; h++) {
    const float c = std::max(lift_at(a, h), lift_at(b, h));
    const float f = std::min(c, std::max(floor_at(a, h), floor_at(b, h)));
    const int dc = static_cast<int>(std::lround(std::min(c, p.max_lift_c) * 10.0f));
    l.hour_lift_dc[h] = static_cast<uint8_t>(std::clamp(dc, 0, 255));
    l.hour_floor_dc[h] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(f * 10.0f)), 0, dc));
    // The window's hours that fall inside its span only.
    const uint8_t rel = static_cast<uint8_t>((h + 24 - l.start_hour) % 24);
    if (rel < l.hours && l.hour_lift_dc[h] > 0 && c >= top_c) {
      top_c = c;
      top_floor_c = f;
    }
  }
  l.lift_c = std::round(std::min(top_c, p.max_lift_c) * 10.0f) / 10.0f;
  l.floor_share = top_c > 0.0f ? std::clamp(top_floor_c / top_c, 0.0f, 1.0f) : 1.0f;
  l.skip_mask = 0;
  return l;
}

/// Share of a lag lift that moves the band's floor, from the share of the house (by
/// weight) whose rooms lag: one or two rooms open only the band's top, so Odin heats
/// more where it is cheap and V6 sends that heat to the lagging rooms; half the house
/// or more lagging moves the whole band.
static constexpr float FLOOR_SHARE_MIN = 0.2f;
inline float floor_share_for(float lagging_share) {
  if (!std::isfinite(lagging_share))
    return 1.0f;
  return std::clamp(2.0f * lagging_share, FLOOR_SHARE_MIN, 1.0f);
}

/// A room more than twice the comfort band below its target calls for heat now, however
/// small its share of the house (user rule 2026-11-14: Laura 2.3 °C behind with its loop
/// fully open, the house 0.4 °C above target, Odin off from 03 to 08). While the call is
/// on, the lag lift moves the whole band (floor share 1) by the full allowed lift from
/// this hour, so Odin must heat; it ends when the room is back within the band.
/// Below twice the band a lagging room still only opens the band's top (floor_share_for).
static constexpr float COLD_CALL_BANDS = 2.0f;
struct ColdRoomCall {
  bool engaged = false;
  bool update(float deficit_c, float band_c) {
    if (!std::isfinite(deficit_c) || !(band_c > 0.0f))
      return engaged = false;
    if (!engaged && deficit_c > COLD_CALL_BANDS * band_c)
      engaged = true;
    else if (engaged && deficit_c <= band_c)
      engaged = false;
    return engaged;
  }
};

/// A cold-room call well behind (three bands or more) heats from this hour whatever the
/// price; one less behind may wait a few hours for cheaper heat (cold_call_start_in_h).
static constexpr float COLD_URGENT_BANDS = 3.0f;
static constexpr int COLD_DEFER_MAX_H = 4;

/// How far a cold-room call lifts the band: enough to put its floor above the house as
/// it is now (so Odin must heat), plus what the room needs to get back into its band,
/// at least the minimum lift and never more than the maximum. A room 1.1 K behind in a
/// house 0.7 K above its floor got the full 1.5 K before (2026-11-16, Stue).
inline float cold_call_lift_c(float house_c, float band_floor_c, float deficit_c, float band_c, const LiftParams &p) {
  if (!std::isfinite(house_c) || !std::isfinite(band_floor_c) || !std::isfinite(deficit_c))
    return p.max_lift_c;
  const float need = std::max(0.0f, house_c - band_floor_c) + std::max(0.0f, deficit_c - band_c);
  return std::clamp(need, p.min_lift_c, p.max_lift_c);
}

/// What a lagging room still lacks after its forecast (the planner's room forecast on the
/// house plan without a lift, sun and weather included): how far the best of its next
/// `window_h` hours stays below target − band. 0 when the room gets back on its own (a
/// sunny day: 22 Nov 2026, Stue Repo 1.4 K behind at 09, forecast 24.4 by noon); NAN
/// without a forecast. expected[k] is the end of hour k.
inline float forecast_shortfall_c(const float *expected, int n, int window_h, float target_c, float band_c) {
  if (expected == nullptr || n <= 0 || window_h <= 0 || !std::isfinite(target_c))
    return NAN;
  float best = -INFINITY;
  for (int k = 0; k < n && k < window_h; k++)
    if (std::isfinite(expected[k]))
      best = std::max(best, expected[k]);
  if (!std::isfinite(best))
    return NAN;
  return std::max(0.0f, target_c - band_c - best);
}

/// A cold-room call sized by the room's share: Odin sees only the house's weighted
/// temperature, and V6 sends the heat to the rooms that are open, so the house needs to
/// rise by share × what the room lacks, not by all of it (plus enough to put the floor
/// above the house, so Odin heats at all). `shortfall_c` is below target − band
/// (forecast_shortfall_c, or the deficit less the band without a forecast); 0 → no lift.
inline float share_lift_c(float house_c, float band_floor_c, float shortfall_c, float share, const LiftParams &p) {
  if (!std::isfinite(shortfall_c))
    return NAN;
  if (!(shortfall_c > 0.0f))
    return 0.0f;
  const float s = std::isfinite(share) && share > 0.0f ? std::min(share, 1.0f) : 1.0f;
  const float above = std::isfinite(house_c) && std::isfinite(band_floor_c) ? std::max(0.0f, house_c - band_floor_c) : 0.0f;
  return std::clamp(above + s * shortfall_c, p.min_lift_c, p.max_lift_c);
}

/// A loop V6 has held fully open for half an hour takes no more water: the room's forecast,
/// which shares the house's heat out to the open loops, then promises more than reaches
/// it, and only a warmer flow helps. A lagging room on such a loop lifts by its own
/// deficit, bounded by their share (saturated_share_lift_c), not by forecast × share (night to 28 Nov
/// 2026: Stue at 100 % from 20 to 07, forecast lack 0, lift 0.3 K; Stue 21.4 → 20.3 while
/// the flow stayed at 29–34 °C of Asgard's 37).
static constexpr float SATURATED_OPENING = 0.95f;
static constexpr uint32_t SATURATED_MIN_S = 1800;
inline bool loop_saturated(float opening_ratio, uint32_t saturated_s) {
  return opening_ratio >= SATURATED_OPENING && saturated_s >= SATURATED_MIN_S;
}

/// A saturated loop takes no more flow, only warmer water, so a few cold rooms on such
/// loops still justify some lift beyond their share, but a bounded one: the share lift
/// (share_lift_c on the deficit less the band) plus at most SATURATED_WARMER_C for the
/// warmer water, never more than the full cold-call lift. 23 Dec 2026: Stue and Stue Repo
/// (2 of 12 zones, 1.7 K shortfall, loops at 100 %) moved the whole house band 1.5 K and
/// Odin planned about 35 kWh to heat the house 0.9 K above target; this gives 0.8 K. A house
/// where many rooms are cold (share about 0.6 and up) still gets the full lift.
static constexpr float SATURATED_WARMER_C = 0.5f;
inline float saturated_share_lift_c(float house_c, float band_floor_c, float deficit_c, float band_c, float share,
                                    const LiftParams &p) {
  const float full = cold_call_lift_c(house_c, band_floor_c, deficit_c, band_c, p);
  if (!std::isfinite(deficit_c) || !std::isfinite(share) || !(share > 0.0f))
    return full;
  const float shortfall = std::max(0.0f, deficit_c - band_c);
  const float s = std::min(share, 1.0f);
  const float bonus = std::min(SATURATED_WARMER_C, (1.0f - s) * shortfall);
  const float share_lift = share_lift_c(house_c, band_floor_c, shortfall, s, p);
  if (!std::isfinite(share_lift))
    return full;
  return std::clamp(std::min(full, share_lift + bonus), p.min_lift_c, p.max_lift_c);
}

/// When a cold-room call that is not urgent starts: the hour s in 0..max_defer_h whose
/// `len` hours cost least on average, each hour of waiting counted `penalty_per_h` dearer
/// (the room stays behind meanwhile). 0 when a price in the span is unknown.
inline int cold_call_start_in_h(const float *price_rel, size_t n, int len, int max_defer_h = COLD_DEFER_MAX_H,
                                float penalty_per_h = 0.03f) {
  if (price_rel == nullptr || len <= 0)
    return 0;
  int best = 0;
  float best_cost = INFINITY;
  for (int s = 0; s <= max_defer_h; s++) {
    if (static_cast<size_t>(s + len) > n)
      break;
    float sum = 0.0f;
    for (int k = s; k < s + len; k++) {
      if (!std::isfinite(price_rel[k]))
        return 0;
      sum += price_rel[k];
    }
    const float cost = sum / static_cast<float>(len) * (1.0f + penalty_per_h * static_cast<float>(s));
    if (cost < best_cost) {
      best_cost = cost;
      best = s;
    }
  }
  return best;
}

/// A warm-up the user starts for one room (the room's sheet, or HA): a cold-room call by
/// hand, without the forecast and share that size the automatic one (25 Nov 2026: the
/// bedroom aired at 10, 1.9 K behind, the call lifted 0 K on a forecast that counted on
/// heat Odin did not plan). «Heat now» lifts from this hour whatever the price; «heat
/// cheaply» starts at the cheapest hour within COLD_DEFER_MAX_H, as a call that is not
/// urgent. It ends when the room is back within the band, or after WARMUP_MAX_S, and can be
/// stopped (user choices 2026-11-25).
static constexpr uint32_t WARMUP_MAX_S = 6U * 3600U;
static constexpr size_t WARMUP_N = 4;
struct RoomWarmup {
  char room_id[32] = {};
  bool cheap = false;
  uint32_t start_ts = 0;
  uint32_t until_ts = 0;
  bool active() const { return room_id[0] != '\0'; }
  /// Back within the band (deficit = target − room), or the time is up. A room without a
  /// reading keeps its warm-up until the time is up.
  bool done(float deficit_c, float band_c, uint32_t now) const {
    return now >= until_ts || (std::isfinite(deficit_c) && deficit_c <= band_c);
  }
  /// Whole hours left, rounded up (at least 1 while it runs).
  int hours_left(uint32_t now) const {
    if (now >= until_ts)
      return 0;
    return static_cast<int>((until_ts - now + 3599U) / 3600U);
  }
};
struct Warmups {
  RoomWarmup w[WARMUP_N];
  RoomWarmup *find(const char *room_id) {
    for (auto &x : w)
      if (x.active() && room_id != nullptr && std::strncmp(x.room_id, room_id, sizeof(x.room_id)) == 0)
        return &x;
    return nullptr;
  }
  bool any() const {
    for (const auto &x : w)
      if (x.active())
        return true;
    return false;
  }
  /// Starts the room's warm-up, or restarts it with the new mode; a full set drops the oldest.
  RoomWarmup &start(const char *room_id, bool cheap, uint32_t now) {
    RoomWarmup *slot = find(room_id);
    for (size_t i = 0; slot == nullptr && i < WARMUP_N; i++)
      if (!w[i].active())
        slot = &w[i];
    if (slot == nullptr) {
      slot = &w[0];
      for (auto &x : w)
        if (x.start_ts < slot->start_ts)
          slot = &x;
    }
    *slot = RoomWarmup{};
    std::strncpy(slot->room_id, room_id, sizeof(slot->room_id) - 1);
    slot->cheap = cheap;
    slot->start_ts = now;
    slot->until_ts = now + WARMUP_MAX_S;
    return *slot;
  }
  bool stop(const char *room_id) {
    RoomWarmup *x = find(room_id);
    if (x == nullptr)
      return false;
    *x = RoomWarmup{};
    return true;
  }
};

/// The lift for the warm-ups that run: the largest need of their rooms (cold_call_lift_c on
/// each room's deficit), lifted over the room's lag window (lag_end_in_h of its floor lag)
/// but never past its time. A «heat now» starts this hour; «heat cheaply» at
/// cold_call_start_in_h. The whole band moves (floor share 1), so Odin must heat. `deficit`
/// and `lead_h` are per warm-up slot; `now_mode` is set when any «heat now» runs.
inline Lift warmup_lift(uint8_t now_hour, const Warmups &ws, const float *deficit, const uint8_t *lead_h,
                        float house_c, float band_floor_c, float band_c, const float *price_rel, size_t n,
                        uint32_t now, const LiftParams &p, bool *now_mode = nullptr) {
  Lift out{};
  if (now_mode != nullptr)
    *now_mode = false;
  for (size_t i = 0; i < WARMUP_N; i++) {
    const RoomWarmup &w = ws.w[i];
    if (!w.active())
      continue;
    const int left = w.hours_left(now);
    if (left <= 0)
      continue;
    // Without a reading: enough to put the floor above the house, as if one band behind.
    const float d = std::isfinite(deficit[i]) ? deficit[i] : 2.0f * band_c;
    const float c = std::max(cold_call_lift_c(house_c, band_floor_c, d, band_c, p), p.min_lift_c);
    const int len = std::min(left, lag_end_in_h(lead_h[i]));
    const int s0 = w.cheap ? cold_call_start_in_h(price_rel, n, len, std::min(COLD_DEFER_MAX_H, left - len)) : 0;
    Lift l = make_lift(now_hour, s0, s0 + len, c, p);
    if (!l.active())
      continue;
    l.floor_share = 1.0f;
    out = merge_lifts(now_hour, out, l, p);
    if (!w.cheap && now_mode != nullptr)
      *now_mode = true;
  }
  return out;
}

/// Leaves a dear hour of the window unlifted when heating at another lifted hour costs
/// less, heat loss included. Heat stored j hours before it is needed loses about j / tau
/// of itself (tau = the house's time constant, C / UA), so hour k is skipped when
///   price[k] > min over earlier lifted hours i of price[i] × (1 + (k − i) / tau).
/// With `defer_before` > 0 a later lifted hour j < defer_before counts too (the heat comes
/// a little later, at price[j] × (1 + (j − k) / tau)): a window that starts in the day's
/// dearest hours then leaves them to the cheaper ones after. The caller sets it to when
/// the heat is needed (the end of a lag window, a preload's peak, a charge's deficit);
/// 0 for an urgent call. Without it a dear hour with no cheaper earlier hour (the first,
/// or one after dearer hours) stays lifted.
/// The largest saving goes first, up to a third of the window's hours (rounded down),
/// since the lift stores only so much. `price_rel[k]` is the price k hours from now
/// (k < n); any unknown price in the window, or no tau, leaves it whole. A saving below
/// `min_saving` (the caller: a share of the house's normal price) is not worth a gap: on a
/// day cheap all through, a few øre between hours left holes in the lift.
static constexpr float TAU_DEFAULT_H = 48.0f;
inline float house_tau_h(float thermal_mass_kwh_per_k, float heat_loss_kw_per_k) {
  if (thermal_mass_kwh_per_k > 0.5f && heat_loss_kw_per_k > 0.01f)
    return thermal_mass_kwh_per_k / heat_loss_kw_per_k;
  return TAU_DEFAULT_H;
}
inline void skip_dearest(Lift &l, uint8_t now_hour, const float *price_rel, size_t n,
                         float tau_h = TAU_DEFAULT_H, int defer_before = 0, float min_saving = 0.0f) {
  l.skip_mask = 0;
  if (!l.active() || price_rel == nullptr || !(tau_h > 0.0f))
    return;
  const size_t start = (l.start_hour + 24U - now_hour) % 24U;
  if (start + l.hours > n)
    return;
  for (size_t k = start; k < start + l.hours; k++)
    if (!std::isfinite(price_rel[k]))
      return;
  // A gap between merged windows is not lifted: it is neither skipped nor a cheaper hour to heat.
  auto off = [&](size_t k) { return !hour_in_lift(l, static_cast<uint8_t>((now_hour + k) % 24U)); };
  auto skipped = [&](size_t k) { return ((l.skip_mask >> ((now_hour + k) % 24U)) & 1U) != 0 || off(k); };
  size_t lifted_hours = 0;
  for (size_t k = start; k < start + l.hours; k++)
    if (!off(k))
      lifted_hours++;
  for (size_t left = lifted_hours / 3U; left > 0; left--) {
    size_t pick = n;
    float best = 0.0f;
    const size_t end = start + l.hours;
    const size_t later_end = std::min<size_t>(end, defer_before > 0 ? static_cast<size_t>(defer_before) : 0);
    for (size_t k = start; k < end; k++) {
      if (skipped(k))
        continue;
      float other = INFINITY;
      for (size_t i = start; i < k; i++)
        if (!skipped(i))
          other = std::min(other, price_rel[i] * (1.0f + static_cast<float>(k - i) / tau_h));
      for (size_t j = k + 1; j < later_end; j++)
        if (!skipped(j))
          other = std::min(other, price_rel[j] * (1.0f + static_cast<float>(j - k) / tau_h));
      const float saving = price_rel[k] - other;
      if (saving > best && saving >= min_saving) {
        best = saving;
        pick = k;
      }
    }
    if (pick == n)
      break;
    l.skip_mask |= 1UL << ((now_hour + pick) % 24U);
  }
}

/// True when two lifts differ enough to justify rewriting Odin's schedule.
inline bool lift_changed(const Lift &a, const Lift &b, float tol_c = 0.25f) {
  if (a.active() != b.active())
    return true;
  if (!a.active())
    return false;
  if (a.skip_mask != b.skip_mask)
    return true;
  if (!a.per_hour && !b.per_hour)
    return a.start_hour != b.start_hour || a.hours != b.hours || std::fabs(a.lift_c - b.lift_c) > tol_c ||
           std::fabs(a.floor_share - b.floor_share) > 0.15f;
  for (uint8_t h = 0; h < 24; h++) {
    if (hour_in_lift(a, h) != hour_in_lift(b, h))
      return true;
    if (std::fabs(lift_at(a, h) - lift_at(b, h)) > tol_c ||
        std::fabs(floor_at(a, h) - floor_at(b, h)) > 0.15f * std::max(a.lift_c, b.lift_c))
      return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Ownership state machine
// ---------------------------------------------------------------------------

enum class Action : uint8_t {
  NONE = 0,     ///< Remote matches what we want
  WRITE_LIFT,   ///< Write `profile` (lifted)
  RESTORE,      ///< Write `profile` (the user's own)
  ADOPT_USER,   ///< Remote changed by the user while we were idle → new baseline
  YIELD,        ///< Remote changed by the user while lifted → stop touching it
};

inline const char *action_name(Action a) {
  switch (a) {
    case Action::WRITE_LIFT: return "write_lift";
    case Action::RESTORE: return "restore";
    case Action::ADOPT_USER: return "adopt_user";
    case Action::YIELD: return "yield";
    case Action::NONE:
    default: return "none";
  }
}

struct OwnerState {
  Profile user{};          ///< The user's own schedule (baseline)
  bool has_user = false;
  Profile written{};       ///< What Touch last wrote (valid while applied)
  bool applied = false;    ///< A lifted profile is believed to be on Odin
  Lift lift{};             ///< The lift that `written` encodes
  Sync sync{};             ///< The setpoint sync that `written` encodes
  /// The user edited the schedule during a lift: leave Odin alone until the
  /// current need has passed (no lift wanted), then resume normally.
  bool yielded = false;
};

struct StepResult {
  Action action = Action::NONE;
  Profile profile{};
};

/// One reconciliation step. `remote` is the schedule read from Odin now.
/// The caller performs the write and then calls `commit()`.
inline StepResult step(OwnerState &s, const Profile &remote, const Lift &want,
                       const Sync &sync = Sync{}) {
  StepResult r{};
  const bool wanting = want.active() || sync.on;
  if (!s.has_user) {
    // First contact: whatever is on Odin is the user's schedule, unless it is
    // the lift we wrote before a reboot (persisted `written`).
    if (s.applied && equivalent(remote, s.written)) {
      // Our lifted copy is still there; the persisted user baseline is missing.
      // Cannot restore safely → yield and leave it to the user.
      s.yielded = true;
      r.action = Action::YIELD;
      return r;
    }
    s.user = remote;
    s.has_user = true;
    s.applied = false;
  }

  if (s.yielded) {
    if (!equivalent(remote, s.user))
      s.user = remote;  // keep following the user's edits
    if (want.active() && !sync.on)
      return r;
    s.yielded = false;
  }

  if (s.applied) {
    if (!equivalent(remote, s.written)) {
      if (equivalent(remote, s.user)) {
        // Someone (Odin factory reset / restore) put the user's profile back.
        s.applied = false;
      } else if (sync.on) {
        // Edited in Odin's UI while synced: Touch owns setpoint and band, so
        // keep the edit as the new baseline and write the sync again.
        s.user = remote;
        s.applied = false;
      } else {
        // Edited in Odin's UI while lifted: the user owns it now.
        s.user = remote;
        s.applied = false;
        s.lift = Lift{};
        s.yielded = want.active();
        r.action = Action::YIELD;
        return r;
      }
    }
  } else if (!equivalent(remote, s.user)) {
    // Edited while we were idle: adopt as the new baseline.
    s.user = remote;
    r.action = Action::ADOPT_USER;
    if (!wanting)
      return r;
  }

  if (wanting) {
    if (s.applied && !lift_changed(s.lift, want) && !sync_changed(s.sync, sync))
      return r;
    r.action = Action::WRITE_LIFT;
    r.profile = apply_lift(apply_sync(s.user, sync), want);
    return r;
  }
  if (s.applied) {
    r.action = Action::RESTORE;
    r.profile = s.user;
  }
  return r;
}

/// Record a successful write performed for `r`.
inline void commit(OwnerState &s, const StepResult &r, const Lift &want, const Sync &sync = Sync{}) {
  if (r.action == Action::WRITE_LIFT) {
    s.written = r.profile;
    s.applied = true;
    s.lift = want;
    s.sync = sync;
  } else if (r.action == Action::RESTORE) {
    s.applied = false;
    s.lift = Lift{};
    s.sync = Sync{};
  }
}

}  // namespace lune_touch_odin
