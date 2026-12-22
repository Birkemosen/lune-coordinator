"""Backport two ESP-IDF RGB LCD fixes into the ESP-IDF 5.5.5 the Touch builds with.

In bounce-buffer mode the DMA EOF ISR picks the bounce buffer to refill from
`bb_eof_count % 2`. ESP-IDF 5.5.5 resets that counter only when
CONFIG_LCD_RGB_RESTART_IN_VSYNC is off. With it on (the Touch profile), the DMA
restarts from bounce buffer 0 at every VSYNC but the counter is never reset, so one
lost EOF interrupt (the ISR held off for longer than one bounce-buffer period)
inverts the parity for good: every refill then lands in the buffer the DMA is
reading. The panel shows the picture shifted up by one bounce buffer (10 lines),
with the start of the first line of every 10-line block stale: static streaks along
the left edge that no redraw clears, until reboot.

Upstream:
- 7227d74bf7 "fix(rgb_lcd): resync bounce buffer index when restarting DMA"
  (espressif/esp-idf#19070): reset bb_eof_count on every VSYNC restart.
- 9cd6bb9f7b "fix(rgb_lcd): recover from excess EOF counts in bounce buffer mode":
  restart on `!=` instead of `<`, so an extra EOF also recovers.
Both are in ESP-IDF v5.5.7. This script is a no-op once the framework has them.

The script edits the framework package in PLATFORMIO_CORE_DIR in place (the
build compiles ESP-IDF from there). It is idempotent and stops the build if the
source does not look like either the 5.5.5 or the fixed version. It then defines
LUNE_RGB_BOUNCE_RESYNC for the firmware sources.
"""

from pathlib import Path

Import("env")  # noqa: F821  (PlatformIO SCons)

FIXED_MARKER = "DMA restart always relaunches from bounce buffer 0"

OLD = """    bool do_restart = false;
#if CONFIG_LCD_RGB_RESTART_IN_VSYNC
    do_restart = true;
#else
    portENTER_CRITICAL_ISR(&panel->spinlock);
    if (panel->flags.need_restart) {
        panel->flags.need_restart = false;
        do_restart = true;
    }
    if (panel->bb_eof_count < panel->expect_eof_count) {
        do_restart = true;
    }
    panel->bb_eof_count = 0;
    portEXIT_CRITICAL_ISR(&panel->spinlock);
#endif // CONFIG_LCD_RGB_RESTART_IN_VSYNC
"""

NEW = """    bool do_restart = false;
    portENTER_CRITICAL_ISR(&panel->spinlock);
#if CONFIG_LCD_RGB_RESTART_IN_VSYNC
    do_restart = true;
#else
    if (panel->flags.need_restart) {
        panel->flags.need_restart = false;
        do_restart = true;
    }
    if (panel->bb_eof_count != panel->expect_eof_count) {
        do_restart = true;
    }
#endif // CONFIG_LCD_RGB_RESTART_IN_VSYNC
    // DMA restart always relaunches from bounce buffer 0. Keep the software index in sync
    // (Lune Touch backport of ESP-IDF 7227d74bf7 + 9cd6bb9f7b)
    panel->bb_eof_count = 0;
    portEXIT_CRITICAL_ISR(&panel->spinlock);
"""

framework_dir = env.PioPlatform().get_package_dir("framework-espidf")  # noqa: F821
if framework_dir is None:
    raise RuntimeError("lune_patch_rgb_bounce_resync: framework-espidf package not found")
source = Path(framework_dir) / "components/esp_lcd/rgb/esp_lcd_panel_rgb.c"
text = source.read_text(encoding="utf-8")

if FIXED_MARKER in text:
    print(f"lune_patch_rgb_bounce_resync: bounce-buffer resync present in {source}")
elif text.count(OLD) == 1:
    source.write_text(text.replace(OLD, NEW, 1), encoding="utf-8")
    print(f"lune_patch_rgb_bounce_resync: backported bounce-buffer resync into {source}")
else:
    raise RuntimeError(
        f"lune_patch_rgb_bounce_resync: unexpected ESP-IDF RGB LCD source, cannot patch {source}"
    )

# rpi_dpi_rgb.cpp refuses to compile on ESP-IDF 5.5.0-5.5.6 without this define and
# logs it at boot, so a firmware without the resync can neither be built nor go unnoticed.
env.Append(CPPDEFINES=[("LUNE_RGB_BOUNCE_RESYNC", 1)])  # noqa: F821
