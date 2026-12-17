#ifdef USE_ESP32_VARIANT_ESP32S3

#include "rpi_dpi_rgb.h"
#include "esphome/core/gpio.h"
#include "esphome/core/log.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_idf_version.h"
#include "sdkconfig.h"

// ESP-IDF 5.5.0-5.5.6 lose the bounce-buffer index for good after one lost DMA EOF
// (espressif/esp-idf#19070): static streaks along the left edge until reboot.
// lune_patch_rgb_bounce_resync.py backports the fix and defines LUNE_RGB_BOUNCE_RESYNC.
#if ESP_IDF_VERSION_MAJOR == 5 && ESP_IDF_VERSION_MINOR == 5 && ESP_IDF_VERSION_PATCH < 7
#ifndef LUNE_RGB_BOUNCE_RESYNC
#error "rpi_dpi_rgb: ESP-IDF RGB bounce-buffer resync backport missing (lune_patch_rgb_bounce_resync.py did not run)"
#endif
#define LUNE_RGB_BOUNCE_RESYNC_STATE "backported"
#elif defined(LUNE_RGB_BOUNCE_RESYNC)
#define LUNE_RGB_BOUNCE_RESYNC_STATE "in ESP-IDF"
#else
#define LUNE_RGB_BOUNCE_RESYNC_STATE "unknown for this ESP-IDF"
#endif

namespace esphome {
namespace rpi_dpi_rgb {

// Diagnostics: both run in the RGB panel ISR (CONFIG_LCD_RGB_ISR_IRAM_SAFE), so IRAM
// only, no logging, no PSRAM access. Both ISRs run on the core that created the panel,
// so the cycle counter is consistent between them.
static bool IRAM_ATTR on_vsync_isr(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *ctx) {
  auto *self = static_cast<RpiDpiRgb *>(ctx);
  self->isr_vsync_cycles_ = esp_cpu_get_cycle_count();
  return false;
}

static bool IRAM_ATTR on_frame_buf_complete_isr(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *,
                                                void *ctx) {
  auto *self = static_cast<RpiDpiRgb *>(ctx);
  const uint32_t vsync = self->isr_vsync_cycles_;
  if (vsync == 0)
    return false;
  const uint32_t lag = esp_cpu_get_cycle_count() - vsync;
  if (lag < self->isr_min_cycles_)
    self->isr_min_cycles_ = lag;
  if (lag > self->isr_max_cycles_)
    self->isr_max_cycles_ = lag;
  self->isr_frames_ = self->isr_frames_ + 1;
  return false;
}

void RpiDpiRgb::setup() {
  this->reset_display_();
  esp_lcd_rgb_panel_config_t config{};
  config.flags.fb_in_psram = 1;
  config.bounce_buffer_size_px = this->width_ * 10;
  config.num_fbs = 1;
  config.dma_burst_size = 64;
  config.timings.h_res = this->width_;
  config.timings.v_res = this->height_;
  config.timings.hsync_pulse_width = this->hsync_pulse_width_;
  config.timings.hsync_back_porch = this->hsync_back_porch_;
  config.timings.hsync_front_porch = this->hsync_front_porch_;
  config.timings.vsync_pulse_width = this->vsync_pulse_width_;
  config.timings.vsync_back_porch = this->vsync_back_porch_;
  config.timings.vsync_front_porch = this->vsync_front_porch_;
  config.timings.flags.pclk_active_neg = this->pclk_inverted_;
  config.timings.pclk_hz = this->pclk_frequency_;
  config.clk_src = LCD_CLK_SRC_PLL160M;
  size_t data_pin_count = sizeof(this->data_pins_) / sizeof(this->data_pins_[0]);
  for (size_t i = 0; i != data_pin_count; i++) {
    config.data_gpio_nums[i] = this->data_pins_[i]->get_pin();
  }
  config.data_width = data_pin_count;
  config.disp_gpio_num = -1;
  config.hsync_gpio_num = this->hsync_pin_->get_pin();
  config.vsync_gpio_num = this->vsync_pin_->get_pin();
  config.de_gpio_num = this->de_pin_->get_pin();
  config.pclk_gpio_num = this->pclk_pin_->get_pin();
  esp_err_t err = esp_lcd_new_rgb_panel(&config, &this->handle_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "lcd_new_rgb_panel failed: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  ESP_ERROR_CHECK(esp_lcd_panel_reset(this->handle_));
  esp_lcd_rgb_panel_event_callbacks_t callbacks{};
  callbacks.on_vsync = on_vsync_isr;
  callbacks.on_frame_buf_complete = on_frame_buf_complete_isr;
  err = esp_lcd_rgb_panel_register_event_callbacks(this->handle_, &callbacks, this);
  if (err != ESP_OK)
    ESP_LOGW(TAG, "bounce lag diagnostics off: %s", esp_err_to_name(err));
  ESP_ERROR_CHECK(esp_lcd_panel_init(this->handle_));
  ESP_LOGI(TAG, "bounce-buffer resync: %s", LUNE_RGB_BOUNCE_RESYNC_STATE);
  if (this->enable_pin_ != nullptr) {
    ESP_LOGI(TAG, "7B panel power sequence: DISP/backlight high after RGB init");
    this->enable_pin_->digital_write(true);
  }
}

void RpiDpiRgb::loop() {
  // Bounce-buffer refill lag every 10 s: a warning when the worst refill of the window
  // used more than half its budget beyond the baseline, otherwise debug.
  const uint32_t now = millis();
  if (now - this->lag_log_ms_ < 10000)
    return;
  this->lag_log_ms_ = now;
  const LagStats stats = this->take_lag_stats();
  if (stats.frames == 0)
    return;
  if (stats.min_us < this->lag_baseline_us_)
    this->lag_baseline_us_ = stats.min_us;
  const uint32_t excess = stats.max_us - this->lag_baseline_us_;
  const uint32_t budget = this->bounce_budget_us();
  if (excess * 2 >= budget) {
    ESP_LOGW(TAG, "bounce refill late: worst +%u us over baseline %u us (budget %u us per refill), %u frames",
             (unsigned) excess, (unsigned) this->lag_baseline_us_, (unsigned) budget, (unsigned) stats.frames);
  } else {
    ESP_LOGD(TAG, "bounce refill: worst +%u us over baseline %u us (budget %u us), %u frames", (unsigned) excess,
             (unsigned) this->lag_baseline_us_, (unsigned) budget, (unsigned) stats.frames);
  }
}

RpiDpiRgb::LagStats RpiDpiRgb::take_lag_stats() {
  // The ISR can run between these reads; a sample lost or counted twice is fine for a
  // 10 s diagnostics window.
  const uint32_t mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
  LagStats stats;
  stats.frames = this->isr_frames_;
  if (stats.frames != 0) {
    stats.min_us = this->isr_min_cycles_ / mhz;
    stats.max_us = this->isr_max_cycles_ / mhz;
  }
  this->isr_frames_ = 0;
  this->isr_min_cycles_ = UINT32_MAX;
  this->isr_max_cycles_ = 0;
  return stats;
}

uint32_t RpiDpiRgb::bounce_budget_us() const {
  if (this->pclk_frequency_ == 0)
    return 0;
  const uint64_t line_clocks =
      this->width_ + this->hsync_pulse_width_ + this->hsync_back_porch_ + this->hsync_front_porch_;
  return static_cast<uint32_t>(line_clocks * 10U * 1000000ULL / this->pclk_frequency_);
}

void RpiDpiRgb::draw_pixels_at(int x_start, int y_start, int w, int h, const uint8_t *ptr, display::ColorOrder order,
                               display::ColorBitness bitness, bool big_endian, int x_offset, int y_offset, int x_pad) {
  if (w <= 0 || h <= 0)
    return;
  if (bitness != display::COLOR_BITNESS_565) {
    return display::Display::draw_pixels_at(x_start, y_start, w, h, ptr, order, bitness, big_endian, x_offset, y_offset,
                                            x_pad);
  }
  x_start += this->offset_x_;
  y_start += this->offset_y_;
  esp_err_t err = ESP_OK;
  if (x_offset == 0 && x_pad == 0 && y_offset == 0) {
    err = esp_lcd_panel_draw_bitmap(this->handle_, x_start, y_start, x_start + w, y_start + h, ptr);
  } else {
    auto stride = x_offset + w + x_pad;
    for (int y = 0; y != h; y++) {
      err = esp_lcd_panel_draw_bitmap(this->handle_, x_start, y + y_start, x_start + w, y + y_start + 1,
                                      ptr + ((y + y_offset) * stride + x_offset) * 2);
      if (err != ESP_OK)
        break;
    }
  }
  if (err != ESP_OK)
    ESP_LOGE(TAG, "lcd_lcd_panel_draw_bitmap failed: %s", esp_err_to_name(err));
}

int RpiDpiRgb::get_width() {
  switch (this->rotation_) {
    case display::DISPLAY_ROTATION_90_DEGREES:
    case display::DISPLAY_ROTATION_270_DEGREES:
      return this->get_height_internal();
    default:
      return this->get_width_internal();
  }
}

int RpiDpiRgb::get_height() {
  switch (this->rotation_) {
    case display::DISPLAY_ROTATION_90_DEGREES:
    case display::DISPLAY_ROTATION_270_DEGREES:
      return this->get_width_internal();
    default:
      return this->get_height_internal();
  }
}

void RpiDpiRgb::draw_pixel_at(int x, int y, Color color) {
  if (!this->get_clipping().inside(x, y))
    return;

  switch (this->rotation_) {
    case display::DISPLAY_ROTATION_0_DEGREES:
      break;
    case display::DISPLAY_ROTATION_90_DEGREES:
      std::swap(x, y);
      x = this->width_ - x - 1;
      break;
    case display::DISPLAY_ROTATION_180_DEGREES:
      x = this->width_ - x - 1;
      y = this->height_ - y - 1;
      break;
    case display::DISPLAY_ROTATION_270_DEGREES:
      std::swap(x, y);
      y = this->height_ - y - 1;
      break;
  }
  auto pixel = convert_big_endian(display::ColorUtil::color_to_565(color));

  this->draw_pixels_at(x, y, 1, 1, (const uint8_t *) &pixel, display::COLOR_ORDER_RGB, display::COLOR_BITNESS_565, true,
                       0, 0, 0);
  App.feed_wdt();
}

void RpiDpiRgb::dump_config() {
  ESP_LOGCONFIG("", "RPI_DPI_RGB LCD");
  ESP_LOGCONFIG(TAG,
                "  Height: %u\n"
                "  Width: %u\n"
                "  Bounce-buffer resync: %s (ESP-IDF %s)",
                this->height_, this->width_, LUNE_RGB_BOUNCE_RESYNC_STATE, esp_get_idf_version());
  LOG_PIN("  DE Pin: ", this->de_pin_);
  LOG_PIN("  Enable Pin: ", this->enable_pin_);
  LOG_PIN("  Reset Pin: ", this->reset_pin_);
  size_t data_pin_count = sizeof(this->data_pins_) / sizeof(this->data_pins_[0]);
  char pin_summary[GPIO_SUMMARY_MAX_LEN];
  for (size_t i = 0; i != data_pin_count; i++) {
    this->data_pins_[i]->dump_summary(pin_summary, sizeof(pin_summary));
    ESP_LOGCONFIG(TAG, "  Data pin %d: %s", i, pin_summary);
  }
}

void RpiDpiRgb::reset_display_() const {
  if (this->reset_pin_ != nullptr) {
    ESP_LOGI(TAG, "7B panel power sequence: reset low");
    this->reset_pin_->setup();
    this->reset_pin_->digital_write(false);
    delay(20);
    ESP_LOGI(TAG, "7B panel power sequence: reset high");
    this->reset_pin_->digital_write(true);
    delay(120);
  }
  if (this->enable_pin_ != nullptr) {
    this->enable_pin_->setup();
    ESP_LOGI(TAG, "7B panel power sequence: DISP/backlight low before RGB init");
    this->enable_pin_->digital_write(false);
  }
}

}  // namespace rpi_dpi_rgb
}  // namespace esphome

#endif  // USE_ESP32_VARIANT_ESP32S3
