#include "power_imu.h"
#include "findmy_beacon.h"
#include "flash_safe.h"
#include <Wire.h>
#include <XPowersLib.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include "board_config.h"
#include "display_touch.h"
#include "audio_codec.h"
#include "sd_storage.h"
#include "settings.h"
#include "net/wifi_manager.h"
#include "muse/muse_ble.h"

static XPowersAXP2101 pmu;
static bool s_pmu_ok = false, s_imu_ok = false;
static volatile bool s_usb = false;  // USB (VBUS) power present, read from the PMU
static volatile bool s_nap = false, s_rec = false, s_shake = false, s_lift = false;
static volatile uint32_t s_activity = 0;
static float s_last_mag = 1.0f;

static uint8_t bcd2dec(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
static uint8_t dec2bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

bool power_begin() {
  s_pmu_ok = pmu.begin(Wire, ADDR_AXP2101, I2C_SDA, I2C_SCL);
  if (s_pmu_ok) {
    pmu.enableBattVoltageMeasure();
    pmu.enableBattDetection();
    pmu.disableTSPinMeasure();
    pmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    pmu.clearIrqStatus();
    pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ | XPOWERS_AXP2101_PKEY_LONG_IRQ);
  }
  // QMI8658: accel only, +-4g, 125 Hz
  uint8_t id = 0;
  if (i2c_read_reg(ADDR_QMI8658, 0x00, &id, 1) && id == 0x05) {
    i2c_write_reg(ADDR_QMI8658, 0x02, 0x60);  // auto-increment
    i2c_write_reg(ADDR_QMI8658, 0x03, 0x16);  // aFS 4g, ODR 125Hz
    i2c_write_reg(ADDR_QMI8658, 0x08, 0x01);  // enable accel
    s_imu_ok = true;
  }
  power_note_activity();
  return s_pmu_ok;
}

int power_battery_pct() {
  if (!s_pmu_ok) return -1;
  i2c_lock();
  int v = pmu.isBatteryConnect() ? pmu.getBatteryPercent() : -1;
  i2c_unlock();
  return v;
}
bool power_charging() {
  if (!s_pmu_ok) return false;
  i2c_lock();
  bool c = pmu.isCharging();
  i2c_unlock();
  return c;
}
void power_note_activity() { s_activity = millis(); }
bool power_usb_connected() { return s_usb; }
bool power_is_napping() { return s_nap; }
void power_set_recording(bool r) { s_rec = r; if (r) power_note_activity(); }
bool imu_take_shake() { bool v = s_shake; s_shake = false; return v; }
bool imu_take_lift() { bool v = s_lift; s_lift = false; return v; }

void power_shutdown() {
  sd_unmount();
  if (s_pmu_ok) { i2c_lock(); pmu.shutdown(); i2c_unlock(); }
}

static bool imu_read_mag(float &mag) {
  uint8_t b[6];
  if (!s_imu_ok || !i2c_read_reg(ADDR_QMI8658, 0x35, b, 6)) return false;
  float x = (int16_t)(b[0] | b[1] << 8) / 8192.0f;
  float y = (int16_t)(b[2] | b[3] << 8) / 8192.0f;
  float z = (int16_t)(b[4] | b[5] << 8) / 8192.0f;
  mag = sqrtf(x * x + y * y + z * z);
  return true;
}

static void imu_poll() {
  float m;
  if (!imu_read_mag(m)) return;
  float delta = fabsf(m - s_last_mag);
  s_last_mag = m;
  if (delta > 0.9f) s_shake = true;  // eyes react only; pocket motion must not keep the screen awake
  else if (delta > 0.35f) { s_lift = true; }
}

static void enter_nap() {
  s_nap = true;
  audio_pa_enable(false);
  display_power(false);
  gpio_wakeup_enable((gpio_num_t)PIN_BOOT, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  // No motion- or touch-wake: the device lives in a pocket. Only the buttons or USB power wake it.
  // The side power button sits on the PMU, not on a GPIO, so its press is polled over I2C on each timer wake.
  esp_sleep_enable_timer_wakeup(500 * 1000);  // the PMU latches the press, so slower polling only delays the wake
  if (s_pmu_ok) { i2c_lock(); pmu.clearIrqStatus(); i2c_unlock(); }
  findmy_quiesce();  // a Find My burst must not straddle a light sleep
  uint32_t sleeps = 0;
  for (;;) {
    esp_light_sleep_start();
    uint32_t cause = esp_sleep_get_wakeup_cause();
    if (cause == ESP_SLEEP_WAKEUP_GPIO) break;
    if (s_pmu_ok) {
      i2c_lock();
      pmu.getIrqStatus();
      bool shortPress = pmu.isPekeyShortPressIrq(), longPress = pmu.isPekeyLongPressIrq();
      pmu.clearIrqStatus();
      bool vbus = pmu.isVbusIn();  // plugged into USB: wake and stay awake
      i2c_unlock();
      if (longPress) power_shutdown();
      if (shortPress || vbus) break;
    }
    if (++sleeps % 120 == 0) findmy_nap_burst();  // 120 x 500 ms: the beacon's once-a-minute burst
  }
}

static void wake() {
  s_nap = false;
  power_note_activity();
  display_power(true);
  wifi_on_wake();  // explicit disconnect/connect cycle with backoff
}

void power_task(void *) {
  uint32_t lastPmu = 0, lastVbus = 0;
  for (;;) {
    imu_poll();
    if (!s_nap && display_last_touch_ms() > s_activity) s_activity = display_last_touch_ms();
    if (digitalRead(PIN_BOOT) == LOW && !s_nap) power_note_activity();

    if (s_pmu_ok && millis() - lastPmu > 100) {
      lastPmu = millis();
      i2c_lock();
      pmu.getIrqStatus();
      bool longPress = pmu.isPekeyLongPressIrq(), shortPress = pmu.isPekeyShortPressIrq();
      pmu.clearIrqStatus();
      bool vbus = s_usb;
      if (millis() - lastVbus > 1000) { lastVbus = millis(); vbus = pmu.isVbusIn(); }
      i2c_unlock();
      if (vbus != s_usb) {
        s_usb = vbus;
        Serial.printf("[power] USB %s: auto-nap %s\n", vbus ? "connected" : "disconnected", vbus ? "off" : "on");
        power_note_activity();  // the nap timer starts fresh after unplugging
      }
      if (longPress) power_shutdown();
      if (shortPress && !muse_pair_open()) {
        enter_nap();
        wake();
      }
    }

    // Never nap during BLE pairing: light sleep drops the Bluetooth link and the screen must stay readable
    // for the on-device confirmation.
    if (!s_nap && (muse_pair_open() || muse_pair_confirm_pending())) power_note_activity();
    // Never auto-nap on USB power: light sleep drops USB serial (flashing, logs) and the Wi-Fi sessions
    // (Muse link, uploads). The power button still naps on purpose.
    if (!s_nap && s_usb) power_note_activity();

    if (!s_nap && !s_rec && !audio_is_busy() && g_cfg.nap_timeout > 0 &&
        millis() - s_activity > (uint32_t)g_cfg.nap_timeout * 1000) {
      enter_nap();
      wake();
    }
    vTaskDelay(pdMS_TO_TICKS(40));
  }
}

bool rtc_get(struct tm &t) {
  uint8_t b[7];
  if (!i2c_read_reg(ADDR_PCF85063, 0x04, b, 7)) return false;
  if (b[0] & 0x80) return false;  // oscillator stopped: time invalid
  t = {};
  t.tm_sec = bcd2dec(b[0] & 0x7F);
  t.tm_min = bcd2dec(b[1] & 0x7F);
  t.tm_hour = bcd2dec(b[2] & 0x3F);
  t.tm_mday = bcd2dec(b[3] & 0x3F);
  t.tm_wday = b[4] & 7;
  t.tm_mon = bcd2dec(b[5] & 0x1F) - 1;
  t.tm_year = bcd2dec(b[6]) + 100;
  return true;
}

void rtc_set(const struct tm &t) {
  i2c_lock();
  Wire.beginTransmission(ADDR_PCF85063);
  Wire.write(0x04);
  Wire.write(dec2bcd(t.tm_sec)); Wire.write(dec2bcd(t.tm_min)); Wire.write(dec2bcd(t.tm_hour));
  Wire.write(dec2bcd(t.tm_mday)); Wire.write(t.tm_wday); Wire.write(dec2bcd(t.tm_mon + 1));
  Wire.write(dec2bcd(t.tm_year - 100));
  Wire.endTransmission();
  i2c_unlock();
}

// Seconds since 1970 for a broken-down UTC time (newlib has no timegm).
static time_t utc_epoch(const struct tm &t) {
  int y = t.tm_year + 1900, m = t.tm_mon + 1;
  y -= m <= 2;
  int era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = y - era * 400;
  unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + t.tm_mday - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  long days = era * 146097L + (long)doe - 719468;
  return days * 86400L + t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
}

bool time_is_set() { return time(nullptr) > 1704067200; }  // after 2024-01-01

// The RTC always holds UTC; local (UK) time comes from the TZ rule applied to the system clock.
bool rtc_load_system_time() {
  struct tm t;
  if (!rtc_get(t) || t.tm_year < 124) return false;
  struct timeval tv = {utc_epoch(t), 0};
  settimeofday(&tv, nullptr);
  return true;
}

void rtc_store_system_time() {
  if (!time_is_set()) return;
  time_t n = time(nullptr);
  struct tm t;
  gmtime_r(&n, &t);
  rtc_set(t);
}

static String fmt(const char *f) {
  if (!time_is_set()) return "";
  time_t n = time(nullptr);
  struct tm t;
  localtime_r(&n, &t);
  char buf[32];
  strftime(buf, sizeof buf, f, &t);
  return buf;
}

// Without a valid clock, recordings get a sortable "unsynced_NNNNN" name instead of a bogus 1970 date.
String rtc_stamp() {
  String s = fmt("%Y%m%d_%H%M%S");
  if (s.length()) return s;
  uint32_t n = 0;
  flash_safe([&] {
    Preferences p;
    p.begin("rec", false);
    n = p.getUInt("seq", 0) + 1;
    p.putUInt("seq", n);
    p.end();
  });
  char b[24];
  snprintf(b, sizeof b, "unsynced_%05u", (unsigned)n);
  return b;
}
String rtc_iso() { return fmt("%Y-%m-%dT%H:%M:%S"); }
