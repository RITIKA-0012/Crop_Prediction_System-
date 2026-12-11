// ============================================================
// ESP32-S3 NPK + SOIL MOISTURE MONITOR + DOCTOR
// Dashboard + CSV recorder + status light + editable pins + self-test
//
// Wi-Fi hotspot:  NPK-Monitor / 12345678
// Open on phone:  http://192.168.4.1
//
// SENSORS
//   1) NPK sensor (RS485 / Modbus RTU, 8N1)
//        Nitrogen   register 0x001E
//        Phosphorus register 0x001F
//        Potassium  register 0x0020
//   2) Capacitive Soil Moisture Sensor V2 (analog, 3 wires: VCC, GND, AOUT)
//        AOUT -> an ADC1 pin (GPIO 1 to 10). Default GPIO 4.
//        VCC  -> 3V3 (NOT 5V, so the signal never goes above 3.3 V)
//        GND  -> GND
//        Dry soil gives a HIGH raw value, wet soil gives a LOW raw value.
//        Calibrate once: Settings > Setup > "Set DRY now" (sensor in air)
//        and "Set WET now" (sensor in a glass of water, up to the line).
//
// HOW TO CHANGE THE PINS (two easy ways)
//   1) On the phone: Settings > Setup. Type the new GPIO numbers and press
//      Save. They apply at once and are remembered after a reboot.
//   2) In this file: edit the #define lines in the "DEFAULT SETTINGS" block
//      below. If you already saved settings on the phone, set
//      FORCE_DEFAULTS to 1, upload once, then set it back to 0.
//
// The dashboard has six pages (bottom bar on a phone, left column on a PC):
//   Live      Nitrogen, Phosphorus, Potassium (mg/kg) + Soil moisture (%)
//   Record    CSV recorder saved in the ESP32 flash
//   Light     status light colour, meaning, brightness slider
//   Pins      read-only HIGH / LOW state of every usable GPIO
//   Doctor    runs tests on BOTH sensors and tells you what is wrong, or
//             clearly says "No NPK sensor detected" / "No moisture sensor
//             detected", with one-tap fixes
//   Settings  Devices, Wiring (pin by pin) and Setup (edit pins, calibrate)
//
// STATUS LIGHT COLOURS
//   Green, solid      all readings OK
//   Green, breathing  all OK and the CSV recorder is running
//   Yellow, solid     1 reading failed (NPK value or moisture)
//   Orange, solid     2 or more readings failed
//   Purple, pulsing   NPK sensor not answering at all
//   Red, blinking     alert (an NPK value above NPK_ALERT_MG)
//   Blue, fast blink  CSV storage full
//
// CSV columns: time, nitrogen_mgkg, phosphorus_mgkg, potassium_mgkg,
//              moisture_pct, moisture_raw
//
// WARNING: GPIOs are 3.3 V only. Never connect a GPIO to 5V.
// WHY GPIO 1-10 FOR MOISTURE: on the ESP32-S3 the ADC2 pins (GPIO 11-20)
// stop working while Wi-Fi is on. Only ADC1 pins (GPIO 1-10) are reliable.
// Arduino IDE: Tools > Partition Scheme must include SPIFFS / LittleFS
// (for example "Default 4MB with spiffs"), or the CSV recorder is disabled.
// Save this file as npk_doctor/npk_doctor.ino (folder name = file name).
// ============================================================

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <driver/gpio.h>
#include <soc/gpio_periph.h>
#include <soc/io_mux_reg.h>
#include <math.h>
#include <time.h>

const char* AP_SSID     = "NPK-Monitor";
const char* AP_PASSWORD = "12345678";

// ============================================================
// DEFAULT SETTINGS  (the phone page Settings > Setup can change them live)
// ============================================================
#define RS485_RX_PIN 14      // ESP32 RECEIVE  <- wire from module RO / RXD
#define RS485_TX_PIN 13      // ESP32 TRANSMIT -> wire to module DI / TXD
#define DE_RE        10      // direction pin, DE and RE tied together
#define RGB_LED_PIN  48      // onboard RGB LED (48 on v1.1 boards, 38 on v1.0)
#define RS485_BAUD   9600    // most NPK sensors use 9600 (4800 / 19200 also exist)
#define NPK_ADDR     1       // Modbus slave address, factory default is 1
#define MOIST_PIN    4       // moisture AOUT, must be ADC1: GPIO 1 to 10
#define MOIST_DRY    2800    // raw value in air (dry). Calibrate on the phone.
#define MOIST_WET    1200    // raw value in water (wet). Calibrate on the phone.
#define FORCE_DEFAULTS 0     // 1 = ignore saved phone settings once

// >>> CHANGE THIS to control light power: 0 (off) to 100 (full) <<<
uint8_t lightPower = 30;

// RED limit: the board LED blinks red and the dashboard shows red above this (mg/kg)
uint16_t NPK_ALERT_MG = 1500;
// ORANGE limit: the dashboard shows an orange "High" above this (LED stays as is)
uint16_t NPK_WARN_MG = 1000;

// Are the sensors connected? Defaults only; the switches in Settings > Devices are saved.
bool EXPECT_NPK = true;
bool EXPECT_MOIST = true;

WebServer server(80);
Preferences prefs;
HardwareSerial rs485(1);

// --------------------------------------------------
// Settings kept in RAM (loaded from flash at boot)
// --------------------------------------------------
struct Cfg {
  uint8_t rx, tx, de, led;
  uint32_t baud;
  uint8_t addr;
  uint8_t mo;        // moisture AOUT pin
  uint16_t dry, wet; // moisture calibration (raw ADC values)
};
const Cfg CFG_DEFAULT = { RS485_RX_PIN, RS485_TX_PIN, DE_RE, RGB_LED_PIN, RS485_BAUD, NPK_ADDR,
                          MOIST_PIN, MOIST_DRY, MOIST_WET };
Cfg cfg = CFG_DEFAULT;   // the settings in use
Cfg chk = CFG_DEFAULT;   // a candidate being checked

// 0 ok, 1 one reading failed, 2 two+ failed, 3 NPK missing, 4 alert, 5 storage full
uint8_t lightMode = 0;
uint8_t missingCount = 0;
uint8_t alertBits = 0;       // 1 = nitrogen, 2 = phosphorus, 4 = potassium

uint8_t ledDuty(uint8_t level) {
  float f = level / 255.0f;
  f = f * f;
  return (uint8_t)(f * 255.0f * lightPower / 100.0f);
}

void ledOut(uint8_t red, uint8_t green, uint8_t blue) {
  neopixelWrite(cfg.led, ledDuty(red), ledDuty(green), ledDuty(blue));
}

// --------------------------------------------------
// Usable GPIOs and pin sampling (read only)
// Not listed: GPIO 19/20 (USB), GPIO 26-32 (flash), GPIO 33-37 (PSRAM on
// N16R8 boards).
// --------------------------------------------------
const uint8_t PIN_LIST[] = {
  0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 21,
  38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48
};

// returns 0 = LOW, 1 = HIGH, 2 = switching
int pinSample(uint8_t pin) {
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[pin]);
  const int SAMPLES = 64;
  int hi = 0;
  for (int i = 0; i < SAMPLES; i++) hi += gpio_get_level((gpio_num_t)pin);
  if (hi == 0) return 0;
  if (hi == SAMPLES) return 1;
  return 2;
}

bool pinUsable(uint8_t p) {
  for (uint8_t i = 0; i < sizeof(PIN_LIST); i++)
    if (PIN_LIST[i] == p) return true;
  return false;
}

// --------------------------------------------------
// Settings check (used by the Save button and by the Doctor)
// issLvl: 1 = warning, 2 = problem
// --------------------------------------------------
String issMsg[12];
uint8_t issLvl[12];
uint8_t issN = 0;

void issAdd(uint8_t lvl, const String& m) {
  if (issN < 12) {
    issLvl[issN] = lvl;
    issMsg[issN] = m;
    issN++;
  }
}

// checks the global 'chk'; returns the worst level (0 ok, 1 warning, 2 problem)
uint8_t checkCfg() {
  issN = 0;
  const char* nm[5] = {"RX", "TX", "DE/RE", "LED", "Moisture"};
  uint8_t p[5] = {chk.rx, chk.tx, chk.de, chk.led, chk.mo};

  for (uint8_t i = 0; i < 5; i++)
    if (!pinUsable(p[i]))
      issAdd(2, String(nm[i]) + " pin GPIO " + String(p[i]) + " cannot be used (USB, flash/PSRAM, or no such pin).");

  for (uint8_t i = 0; i < 5; i++)
    for (uint8_t j = i + 1; j < 5; j++)
      if (p[i] == p[j])
        issAdd(2, String(nm[i]) + " and " + String(nm[j]) + " use the same GPIO " + String(p[i]) + ".");

  for (uint8_t i = 0; i < 5; i++) {
    if (i == 3) continue;   // LED has its own check below
    uint8_t g = p[i];
    if (g == 0 || g == 3 || g == 45 || g == 46)
      issAdd(1, String(nm[i]) + " GPIO " + String(g) + " is a strapping pin. It can work, but a wire on it may block booting.");
    if (i < 3 && (g == 43 || g == 44))
      issAdd(1, String(nm[i]) + " GPIO " + String(g) + " is a UART0 pin. The Serial Monitor can clash with it.");
  }

  if (chk.mo < 1 || chk.mo > 10)
    issAdd(2, "Moisture pin GPIO " + String(chk.mo) + " is not an ADC1 pin. Use GPIO 1 to 10 (ADC2 stops working when Wi-Fi is on).");
  int dd = (int)chk.dry - (int)chk.wet;
  if (dd < 0) dd = -dd;
  if (dd < 100)
    issAdd(2, "Moisture DRY and WET values are too close. Calibrate again (sensor in air, then in water).");
  if (chk.dry > 4095 || chk.wet > 4095)
    issAdd(2, "Moisture DRY / WET values must be 0 to 4095.");

  if (chk.led != 48 && chk.led != 38)
    issAdd(1, "The onboard RGB LED is normally on GPIO 48 or 38.");
  if (chk.baud < 1200 || chk.baud > 230400)
    issAdd(2, "Baud rate must be between 1200 and 230400.");
  if (chk.addr < 1 || chk.addr > 247)
    issAdd(2, "Slave address must be 1 to 247.");

  uint8_t w = 0;
  for (uint8_t k = 0; k < issN; k++)
    if (issLvl[k] > w) w = issLvl[k];
  return w;
}

void saveCfg() {
  prefs.putUChar("rx", cfg.rx);
  prefs.putUChar("tx", cfg.tx);
  prefs.putUChar("de", cfg.de);
  prefs.putUChar("led", cfg.led);
  prefs.putUInt("baud", cfg.baud);
  prefs.putUChar("addr", cfg.addr);
  prefs.putUChar("mo", cfg.mo);
  prefs.putUShort("dry", cfg.dry);
  prefs.putUShort("wet", cfg.wet);
}

void loadCfg() {
  cfg.rx   = prefs.getUChar("rx",   CFG_DEFAULT.rx);
  cfg.tx   = prefs.getUChar("tx",   CFG_DEFAULT.tx);
  cfg.de   = prefs.getUChar("de",   CFG_DEFAULT.de);
  cfg.led  = prefs.getUChar("led",  CFG_DEFAULT.led);
  cfg.baud = prefs.getUInt("baud",  CFG_DEFAULT.baud);
  cfg.addr = prefs.getUChar("addr", CFG_DEFAULT.addr);
  cfg.mo   = prefs.getUChar("mo",   CFG_DEFAULT.mo);
  cfg.dry  = prefs.getUShort("dry", CFG_DEFAULT.dry);
  cfg.wet  = prefs.getUShort("wet", CFG_DEFAULT.wet);
}

// --------------------------------------------------
// RS485 / Modbus
// --------------------------------------------------
#define R_OK      0   // valid reply
#define R_SILENT  1   // nothing came back
#define R_PARTIAL 2   // a few bytes, too short
#define R_BADHDR  3   // wrong address / function / length
#define R_BADCRC  4   // CRC does not match
#define R_EXC     5   // sensor answered with a Modbus exception

// (Re)starts the UART. swap = use TX pin as receive and RX pin as transmit.
void uartStart(uint32_t baud, bool swap) {
  rs485.end();
  if (swap) rs485.begin(baud, SERIAL_8N1, cfg.tx, cfg.rx);
  else      rs485.begin(baud, SERIAL_8N1, cfg.rx, cfg.tx);
  pinMode(cfg.de, OUTPUT);
  digitalWrite(cfg.de, LOW);
  delay(5);
}

void applyUart() {
  uartStart(cfg.baud, false);
}

uint16_t calculateCRC(const byte* data, byte length) {
  uint16_t crc = 0xFFFF;
  for (byte i = 0; i < length; i++) {
    crc ^= data[i];
    for (byte j = 0; j < 8; j++) {
      if (crc & 1) crc = (crc >> 1) ^ 0xA001;
      else crc >>= 1;
    }
  }
  return crc;
}

struct ModbusReply {
  uint8_t st;
  uint8_t n;
  uint8_t buf[16];
  uint16_t val;
  uint8_t exc;
};
ModbusReply mr;   // global on purpose (Arduino IDE prototype quirk)

// Reads one holding register. keepWeb = keep serving the web page while waiting.
// Returns R_xxx and fills 'mr'.
uint8_t modbusRead(uint8_t addr, uint16_t reg, uint16_t timeoutMs, bool keepWeb) {
  byte f[8];
  f[0] = addr;
  f[1] = 0x03;
  f[2] = (byte)(reg >> 8);
  f[3] = (byte)(reg & 0xFF);
  f[4] = 0x00;
  f[5] = 0x01;
  uint16_t crc = calculateCRC(f, 6);
  f[6] = (byte)(crc & 0xFF);
  f[7] = (byte)(crc >> 8);

  while (rs485.available()) rs485.read();

  digitalWrite(cfg.de, HIGH);
  delay(2);
  rs485.write(f, 8);
  rs485.flush();
  digitalWrite(cfg.de, LOW);

  mr.n = 0;
  mr.val = 0;
  mr.exc = 0;
  uint32_t t0 = millis(), tl = t0;
  while (millis() - t0 < timeoutMs) {
    if (rs485.available()) {
      uint8_t c = (uint8_t)rs485.read();
      if (mr.n < 16) mr.buf[mr.n++] = c;
      tl = millis();
    } else {
      if (mr.n > 0 && millis() - tl > 25) break;   // frame finished
      if (keepWeb) server.handleClient();
      else delay(1);
    }
  }

  uint8_t st;
  if (mr.n == 0) {
    st = R_SILENT;
  } else if (mr.n >= 5 && mr.buf[0] == addr && mr.buf[1] == 0x83 &&
             calculateCRC(mr.buf, 3) == (uint16_t)(mr.buf[3] | (mr.buf[4] << 8))) {
    st = R_EXC;
    mr.exc = mr.buf[2];
  } else if (mr.n < 7) {
    st = R_PARTIAL;
  } else if (mr.buf[0] != addr || mr.buf[1] != 0x03 || mr.buf[2] != 2) {
    st = R_BADHDR;
  } else if (calculateCRC(mr.buf, 5) != (uint16_t)(mr.buf[5] | (mr.buf[6] << 8))) {
    st = R_BADCRC;
  } else {
    st = R_OK;
    mr.val = ((uint16_t)mr.buf[3] << 8) | mr.buf[4];
  }
  mr.st = st;
  return st;
}

// --------------------------------------------------
// NPK readings
// --------------------------------------------------
struct NpkData {
  uint16_t v[3];       // N, P, K in mg/kg
  uint32_t lastMs[3];  // when each reading last succeeded
  bool got[3];         // ever succeeded
  bool ok[3];          // succeeded in the last 8 s
  bool any;            // at least one reading OK
  char err[96];
};
NpkData npk;

bool docActive = false;       // the Doctor is using the sensor lines
uint32_t docLastMs = 0;

void npkSetErr(uint8_t st) {
  if (npk.err[0]) return;     // keep the first problem of this round
  switch (st) {
    case R_SILENT:
      strcpy(npk.err, "No answer. Run the Doctor to find the problem.");
      break;
    case R_EXC:
      snprintf(npk.err, sizeof(npk.err), "Sensor refused the register (code %u). Check the register map.", (unsigned)mr.exc);
      break;
    default:
      strcpy(npk.err, "Garbled reply. Wrong baud rate or A/B swapped? Run the Doctor.");
      break;
  }
}

void npkPoll() {
  if (docActive) return;
  const uint16_t regs[3] = {0x001E, 0x001F, 0x0020};
  npk.err[0] = 0;
  for (uint8_t i = 0; i < 3; i++) {
    uint8_t st = modbusRead(cfg.addr, regs[i], 150, true);
    if (st == R_OK) {
      npk.v[i] = mr.val;
      npk.lastMs[i] = millis();
      npk.got[i] = true;
    } else {
      npkSetErr(st);
    }
    uint32_t t = millis();
    while (millis() - t < 100) server.handleClient();
    if (docActive) return;
  }
  Serial.printf("N=%u  P=%u  K=%u mg/kg%s%s\n",
                npk.ok[0] ? npk.v[0] : 0, npk.ok[1] ? npk.v[1] : 0, npk.ok[2] ? npk.v[2] : 0,
                npk.err[0] ? "   ! " : "", npk.err);
}

void npkUpdateFlags() {
  uint32_t now = millis();
  npk.any = false;
  for (uint8_t i = 0; i < 3; i++) {
    npk.ok[i] = npk.got[i] && (now - npk.lastMs[i] < 8000);
    if (npk.ok[i]) npk.any = true;
  }
}

// --------------------------------------------------
// Capacitive soil moisture sensor V2 (analog, ADC1)
// Dry = high raw value, wet = low raw value.
// A reading is "valid" when the signal is steady and not stuck at 0 or 4095.
// --------------------------------------------------
struct MoistData {
  uint16_t raw;      // averaged raw ADC value (0-4095)
  float pct;         // 0 (dry) .. 100 (wet), from the calibration
  bool ok;           // a valid, steady signal was seen recently
  uint8_t fails;     // consecutive bad samples
  char err[96];
};
MoistData moist;
uint32_t lastMoistMs = 0;

void moistApply() {
  analogSetPinAttenuation(cfg.mo, ADC_11db);   // full 0 - 3.1 V range
  pinMode(cfg.mo, INPUT);
}

uint16_t adcAvg(uint8_t pin, uint8_t n, uint16_t* pmin, uint16_t* pmax) {
  uint32_t sum = 0;
  uint16_t mn = 4095, mx = 0;
  for (uint8_t i = 0; i < n; i++) {
    uint16_t v = (uint16_t)analogRead(pin);
    sum += v;
    if (v < mn) mn = v;
    if (v > mx) mx = v;
    delayMicroseconds(300);
  }
  if (pmin) *pmin = mn;
  if (pmax) *pmax = mx;
  return (uint16_t)(sum / n);
}

float moistPct(uint16_t raw) {
  float span = (float)cfg.wet - (float)cfg.dry;
  if (span == 0) return 0;
  float p = ((float)raw - (float)cfg.dry) / span * 100.0f;
  if (p < 0) p = 0;
  if (p > 100) p = 100;
  return p;
}

void moistPoll() {
  if (docActive) return;
  uint16_t mn, mx;
  uint16_t avg = adcAvg(cfg.mo, 24, &mn, &mx);
  moist.raw = avg;
  const char* e = NULL;
  if (avg < 150)            e = "Signal stuck at 0. Check the AOUT wire, GND and the 3V3 power wire.";
  else if (avg > 4050)      e = "Signal stuck high. AOUT may touch 3V3, or the wrong pin is used.";
  else if (mx - mn > 300)   e = "Signal is floating or noisy. The AOUT wire may be loose or not connected.";
  if (!e) {
    moist.ok = true;
    moist.fails = 0;
    moist.err[0] = 0;
    moist.pct = moistPct(avg);
  } else {
    if (moist.fails < 250) moist.fails++;
    strncpy(moist.err, e, sizeof(moist.err) - 1);
    moist.err[sizeof(moist.err) - 1] = 0;
    if (moist.fails >= 3) moist.ok = false;   // ignore a single glitch
  }
}

// --------------------------------------------------
// Clock (set from the phone's browser)
// --------------------------------------------------
bool timeSynced = false;
uint32_t baseEpoch = 0;
uint32_t baseMs = 0;
int32_t tzSec = 0;

String nowText() {
  if (!timeSynced) return "";
  time_t t = (time_t)(baseEpoch + (millis() - baseMs) / 1000) + tzSec;
  struct tm tmv;
  gmtime_r(&t, &tmv);
  char b[24];
  strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S", &tmv);
  return String(b);
}

// --------------------------------------------------
// CSV recorder (LittleFS)
// --------------------------------------------------
const char* LOG_PATH = "/log.csv";
const char* LOG_PREV_PATH = "/log_prev.csv";
const size_t MAX_LOG_BYTES = 1000000;

bool fsReady = false;
bool recOn = false;
bool recFull = false;
uint16_t recIntervalS = 5;
uint32_t recRows = 0;
uint32_t lastLogMs = 0;
String rowBuf;
uint8_t rowBufN = 0;

String csvHeader() {
  return "time,nitrogen_mgkg,phosphorus_mgkg,potassium_mgkg,moisture_pct,moisture_raw\n";
}

size_t logFileSize() {
  if (!fsReady) return 0;
  File f = LittleFS.open(LOG_PATH, FILE_READ);
  if (!f) return 0;
  size_t s = f.size();
  f.close();
  return s;
}

void ensureHeader() {
  if (!fsReady || LittleFS.exists(LOG_PATH)) return;
  File f = LittleFS.open(LOG_PATH, FILE_WRITE);
  if (f) {
    f.print(csvHeader());
    f.close();
  }
}

// An old log with a different header is kept as /log_prev.csv
void archiveOldLogIfHeaderChanged() {
  if (!fsReady || !LittleFS.exists(LOG_PATH)) return;
  File f = LittleFS.open(LOG_PATH, FILE_READ);
  if (!f) return;
  String first = f.readStringUntil('\n');
  f.close();
  String want = csvHeader();
  want.trim();
  first.trim();
  if (first == want) return;
  if (LittleFS.exists(LOG_PREV_PATH)) LittleFS.remove(LOG_PREV_PATH);
  LittleFS.rename(LOG_PATH, LOG_PREV_PATH);
  Serial.println("Old log kept as /log_prev.csv (download at http://192.168.4.1/log_prev.csv).");
}

uint32_t countRows() {
  if (!fsReady) return 0;
  File f = LittleFS.open(LOG_PATH, FILE_READ);
  if (!f) return 0;
  uint32_t n = 0;
  while (f.available()) {
    if (f.read() == '\n') n++;
  }
  f.close();
  return n > 0 ? n - 1 : 0;
}

void flushLog() {
  if (!fsReady || rowBufN == 0) return;
  File f = LittleFS.open(LOG_PATH, FILE_APPEND);
  if (f) {
    f.print(rowBuf);
    f.close();
  }
  rowBuf = "";
  rowBufN = 0;
  if (logFileSize() > MAX_LOG_BYTES ||
      (LittleFS.totalBytes() - LittleFS.usedBytes()) < 20000) {
    recOn = false;
    recFull = true;
  }
}

void logRow() {
  String r;
  r.reserve(80);
  String ts = nowText();
  if (ts.length() == 0) ts = "uptime " + String((unsigned long)(millis() / 1000)) + "s";
  r += ts;
  for (uint8_t i = 0; i < 3; i++) {
    r += ',';
    if (npk.ok[i]) r += String(npk.v[i]);   // blank if that reading failed
  }
  r += ',';
  if (moist.ok) r += String(moist.pct, 1);
  r += ',';
  if (moist.ok) r += String(moist.raw);
  r += '\n';
  rowBuf += r;
  rowBufN++;
  recRows++;
  if (rowBufN >= 10) flushLog();
}

void startRec(uint16_t iv) {
  if (iv < 1) iv = 1;
  if (iv > 3600) iv = 3600;
  recIntervalS = iv;
  ensureHeader();
  recFull = false;
  recOn = true;
  lastLogMs = millis();
}

void stopRec() {
  flushLog();
  recOn = false;
}

void clearLog() {
  rowBuf = "";
  rowBufN = 0;
  recRows = 0;
  recFull = false;
  if (fsReady) LittleFS.remove(LOG_PATH);
  if (recOn) ensureHeader();
}

// --------------------------------------------------
// Status light on the board's RGB LED
//   4 Red blinking   alert        5 Blue fast blink  storage full
//   3 Purple pulsing no NPK answer 2 Orange          2+ readings failed
//   1 Yellow         1 failed     0 Green            all OK (breathing = recording)
// The moisture sensor counts as one reading (only if switched on in Settings).
// --------------------------------------------------
void lightsUpdate() {
  static uint32_t last = 0;
  uint32_t now = millis();
  if (now - last < 25) return;
  last = now;

  npkUpdateFlags();

  alertBits = 0;
  for (uint8_t i = 0; i < 3; i++)
    if (npk.ok[i] && npk.v[i] > NPK_ALERT_MG) alertBits |= (1 << i);

  uint8_t npkMiss = 0, moMiss = 0;
  if (EXPECT_NPK)
    for (uint8_t i = 0; i < 3; i++)
      if (!npk.ok[i]) npkMiss++;
  if (EXPECT_MOIST && !moist.ok) moMiss = 1;
  missingCount = npkMiss + moMiss;

  if (alertBits) {
    lightMode = 4;
    if ((now / 300) % 2) ledOut(255, 0, 0); else ledOut(0, 0, 0);
  } else if (recFull) {
    lightMode = 5;
    if ((now / 150) % 2) ledOut(0, 120, 255); else ledOut(0, 0, 0);
  } else if (npkMiss == 3) {
    lightMode = 3;
    float ph = (now % 1600) / 1600.0f;
    uint8_t v = (uint8_t)(90.0f + 165.0f * (0.5f + 0.5f * sinf(2.0f * PI * ph)));
    ledOut(v * 200 / 255, 0, v);
  } else if (missingCount >= 2) {
    lightMode = 2;
    ledOut(255, 85, 0);
  } else if (missingCount == 1) {
    lightMode = 1;
    ledOut(255, 190, 0);
  } else {
    lightMode = 0;
    if (recOn) {
      float ph = (now % 2000) / 2000.0f;
      ledOut(0, (uint8_t)(127.5f + 127.5f * sinf(2.0f * PI * ph)), 0);
    } else {
      ledOut(0, 255, 0);
    }
  }
}

// --------------------------------------------------
// Web page
// --------------------------------------------------
// The dashboard is stored as several small ORDINARY C strings (not raw strings).
// The Arduino IDE prototype scanner does not understand raw strings and mistakes
// the JavaScript inside them for C functions. handleRoot() sends the pieces in order.

const char PAGE_00[] PROGMEM =
"<!DOCTYPE html>\n"
"<html lang=\"en\">\n"
"<head>\n"
"<meta charset=\"utf-8\">\n"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\">\n"
"<meta name=\"theme-color\" content=\"#1a2026\" media=\"(prefers-color-scheme:dark)\">\n"
"<meta name=\"theme-color\" content=\"#e8ebed\" media=\"(prefers-color-scheme:light)\">\n"
"<title>NPK Monitor</title>\n"
"<style>\n"
":root{\n"
"--bg:#1a2026;--panel:#212930;--line:#323d46;--ink:#e2e7eb;--mute:#8a98a4;--dim:#5b6975;\n"
"--ok:#3ddc84;--bad:#ff4d5a;--hot:#ffb020;--lc:#3ddc84;\n"
"--mono:ui-monospace,SFMono-Regular,Menlo,Consolas,\"Liberation Mono\",monospace;\n"
"--nav:58px;\n"
"}\n"
"@media(prefers-color-scheme:light){:root{\n"
"--bg:#e8ebed;--panel:#f5f6f7;--line:#cfd5da;--ink:#1b2329;--mute:#5f6d78;--dim:#98a4ad;\n"
"--ok:#168a4f;--bad:#cc2236;--hot:#a86a00;\n"
"}}\n"
"*{box-sizing:border-box}\n"
"html{color-scheme:dark light;-webkit-text-size-adjust:100%}\n"
"body{margin:0;background:var(--bg);color:var(--ink);font:15px/1.45 system-ui,-apple-system,\"Segoe UI\",Roboto,\"Helvetica Neue\",Arial,sans-serif}\n"
"[hidden]{display:none!important}\n"
"button{font:inherit;color:inherit}\n"
"a{color:inherit}\n"
":focus-visible{outline:2px solid var(--lc);outline-offset:2px}\n"
".ic{width:20px;height:20px;fill:none;stroke:currentColor;stroke-width:1.7;stroke-linecap:round;stroke-linejoin:round;flex:none}\n"
"/* ---------- navigation: bottom bar on phones, left column on desktop ---------- */\n"
".tabs{position:fixed;left:0;right:0;bottom:0;z-index:20;display:flex;background:var(--panel);border-top:1px solid var(--line);padding-bottom:env(safe-area-inset-bottom)}\n"
".tabs a{flex:1;position:relative;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:3px;height:var(--nav);color:var(--mute);text-decoration:none;font-size:11px}\n"
".tabs a.on{color:var(--ink)}\n"
".tabs a.on::before{content:\"\";position:absolute;top:-1px;left:24%;right:24%;height:3px;background:var(--lc)}\n"
".tabs .brand{display:none}\n"
".main{padding-bottom:calc(var(--nav) + env(safe-area-inset-bottom) + 16px)}\n"
".bar{position:sticky;top:0;z-index:10;display:flex;align-items:center;justify-content:space-between;gap:12px;padding:calc(10px + env(safe-area-inset-top)) 16px 10px;background:var(--bg);border-bottom:1px solid var(--line);font-size:13px;color:var(--mute)}\n"
".bar .t{font-weight:700;color:var(--ink);font-size:15px}\n"
".bar .c{display:flex;align-items:center;gap:8px;min-width:0}\n"
".bar .c span{white-space:nowrap;overflow:hidden;text-overflow:ellipsis}\n"
".dot{width:8px;height:8px;border-radius:50%;background:var(--bad);flex:none}\n"
".dot.ok{background:var(--ok)}\n"
".recb{display:none;align-items:center;gap:6px;color:var(--bad);font-weight:600;white-space:nowrap}\n";

const char PAGE_01[] PROGMEM =
".recb.on{display:inline-flex}\n"
".recb i{width:8px;height:8px;border-radius:50%;background:var(--bad);animation:hard 1.2s steps(1) infinite}\n"
"body.off .pg{opacity:.45}\n"
"@media(min-width:900px){\n"
".tabs{top:0;right:auto;bottom:0;width:200px;flex-direction:column;border-top:0;border-right:1px solid var(--line);padding:20px 10px;gap:2px}\n"
".tabs .brand{display:block;padding:2px 12px 20px;font-weight:700;font-size:16px;line-height:1.2}\n"
".tabs .brand small{display:block;margin-top:2px;font-weight:400;font-size:12px;color:var(--mute)}\n"
".tabs a{flex:none;flex-direction:row;justify-content:flex-start;height:42px;padding:0 12px;gap:12px;font-size:14px;border-radius:3px}\n"
".tabs a.on{background:var(--bg)}\n"
".tabs a.on::before{top:9px;bottom:9px;left:0;right:auto;width:3px;height:auto}\n"
".main{margin-left:200px;padding-bottom:32px}\n"
".bar .t{display:none}\n"
".bar{padding-top:12px}\n"
"}\n"
"/* ---------- shared ---------- */\n"
".pg{max-width:1040px;margin:0 auto;padding:16px;transition:opacity .25s}\n"
".pg.narrow{max-width:680px}\n"
"h2.h{display:flex;align-items:baseline;justify-content:space-between;margin:26px 0 10px;font-size:15px;font-weight:700}\n"
"h2.h:first-child{margin-top:4px}\n"
"h2.h small{font-size:13px;font-weight:400;color:var(--mute)}\n"
".note{margin:12px 0 0;font-size:13px;color:var(--mute)}\n"
".note.warn{color:var(--bad)}\n"
".hint{margin:10px 0 0;font-size:13px;color:var(--mute)}\n"
".mono{font-family:var(--mono)}\n"
"@keyframes breathe{0%,100%{opacity:.4}50%{opacity:1}}\n"
"@keyframes pulse{0%,100%{opacity:.35}50%{opacity:1}}\n"
"@keyframes hard{0%,49%{opacity:1}50%,100%{opacity:.1}}\n"
".a-breathe{animation:breathe 2.6s ease-in-out infinite}\n"
".a-slow{animation:pulse 1.6s ease-in-out infinite}\n"
".a-blink{animation:hard .6s steps(1) infinite}\n"
".a-fast{animation:hard .3s steps(1) infinite}\n"
"@media(prefers-reduced-motion:reduce){.a-breathe,.a-slow,.a-blink,.a-fast,.recb i,.rd.on,.dd[data-s=\"run\"],.pin[data-v=\"2\"] .pv{animation:none!important}}\n"
".btn{display:inline-flex;align-items:center;justify-content:center;gap:8px;border:1px solid var(--line);background:var(--panel);padding:9px 14px;border-radius:3px;cursor:pointer;font-size:14px;text-decoration:none}\n"
".btn:active{background:var(--bg)}\n"
".btn:disabled{opacity:.5;cursor:default}\n"
".btn.pri{background:var(--ink);border-color:var(--ink);color:var(--bg);font-weight:600}\n"
".btn.stop{background:var(--bad);border-color:var(--bad);color:#fff;font-weight:600}\n"
".btn .ic{width:18px;height:18px}\n"
".btn.block{display:flex;width:100%;padding:12px}\n"
"/* ---------- live ---------- */\n"
".hero{position:relative;overflow:hidden;isolation:isolate;margin-bottom:6px;background:var(--panel);border:1px solid var(--line)}\n"
".hero .b1,.hero .b2,.hero .b3{position:absolute;z-index:-1;border-radius:50%;background:var(--lc);transition:background .5s}\n";

const char PAGE_02[] PROGMEM =
".hero .b1{width:190px;height:190px;left:-40px;top:-70px;opacity:.7}\n"
".hero .b2{width:130px;height:130px;left:36%;bottom:-70px;opacity:.5}\n"
".hero .b3{width:90px;height:90px;right:6%;top:-30px;opacity:.45}\n"
".stat{display:flex;align-items:center;gap:16px;padding:22px 20px;background:var(--panel);background:color-mix(in srgb,var(--panel) 52%,transparent);-webkit-backdrop-filter:blur(22px) saturate(150%);backdrop-filter:blur(22px) saturate(150%)}\n"
".stat b{display:block;font-size:22px;font-weight:700;line-height:1.2}\n"
".stat div span{font-size:14px;color:var(--mute)}\n"
".beacon{flex:none;width:18px;height:18px;border-radius:50%;background:var(--lc);box-shadow:0 0 0 5px color-mix(in srgb,var(--lc) 25%,transparent)}\n"
".chans{display:grid;grid-template-columns:1fr;gap:1px;background:var(--line);border:1px solid var(--line)}\n"
"@media(min-width:620px){.chans{grid-template-columns:1fr 1fr}}\n"
"@media(min-width:1100px){.chans{grid-template-columns:1fr 1fr 1fr}}\n"
".ch{background:var(--panel);padding:14px 16px 12px;min-width:0}\n"
".ch-h{display:flex;align-items:center;gap:8px;font-size:14px;color:var(--mute)}\n"
".ch-h .ic{width:18px;height:18px}\n"
".ch-h em{display:inline-flex;align-items:center;margin-left:auto;font-style:normal;font-size:13px;font-weight:600}\n"
".ch-h em i{width:8px;height:8px;border-radius:50%;background:currentColor;margin-right:6px}\n"
".ch-v{display:flex;align-items:baseline;gap:6px;margin:10px 0 2px;white-space:nowrap}\n"
".ch-v b{font:500 42px/1 var(--mono);letter-spacing:-.04em}\n"
".ch-v i{font-style:normal;font-size:14px;color:var(--mute)}\n"
".ch-n{min-height:20px;font-size:13px;color:var(--mute)}\n"
".sp{display:block;width:100%;height:30px;margin-top:6px;color:var(--dim)}\n"
".sp polyline{fill:none;stroke:currentColor;stroke-width:1.5;stroke-linejoin:round;stroke-linecap:round;vector-effect:non-scaling-stroke}\n"
".ch[data-s=\"good\"] .sp{color:var(--ink)}\n"
".ch[data-s=\"good\"] .ch-h em{color:var(--ok)}\n"
".ch[data-s=\"warn\"] .ch-v b,.ch[data-s=\"warn\"] .ch-h em{color:var(--hot)}\n"
".ch[data-s=\"warn\"] .sp{color:var(--hot)}\n"
".ch[data-s=\"bad\"] .ch-v b,.ch[data-s=\"bad\"] .ch-h em{color:var(--bad)}\n"
".ch[data-s=\"bad\"] .sp{color:var(--bad)}\n"
".ch[data-s=\"off\"] .ch-v b{color:var(--dim)}\n"
".ch[data-s=\"off\"] .ch-h em{font-weight:400;color:var(--mute)}\n"
".facts{display:grid;grid-template-columns:1fr 1fr;gap:12px 16px;margin-top:12px}\n"
".facts span{display:block;font-size:13px;color:var(--mute)}\n"
".facts b{font:500 15px var(--mono)}\n";

const char PAGE_03[] PROGMEM =
"/* ---------- record ---------- */\n"
".rl{display:flex;align-items:center;gap:10px;margin-bottom:16px}\n"
".rd{width:10px;height:10px;border-radius:50%;background:var(--dim);flex:none}\n"
".rd.on{background:var(--bad);animation:hard 1.2s steps(1) infinite}\n"
".seg{display:flex;flex-wrap:wrap;gap:0;border:1px solid var(--line);width:max-content;max-width:100%}\n"
".seg button{border:0;border-right:1px solid var(--line);background:transparent;color:var(--mute);padding:9px 16px;cursor:pointer;font:14px var(--mono)}\n"
".seg button:last-child{border-right:0}\n"
".seg button.on{background:var(--ink);color:var(--bg)}\n"
".seg.lock{opacity:.4;pointer-events:none}\n"
".lbl{margin:0 0 8px;font-size:13px;color:var(--mute)}\n"
".acts{display:flex;flex-wrap:wrap;gap:10px;margin-top:14px}\n"
".stats{display:flex;gap:40px;margin:22px 0 4px}\n"
".stats span{display:block;font-size:13px;color:var(--mute)}\n"
".stats b{font:500 28px/1.2 var(--mono)}\n"
"/* ---------- status light ---------- */\n"
".lbig{display:flex;align-items:center;gap:16px;padding:16px;background:var(--panel);border:1px solid var(--line)}\n"
".lbig .ld{width:44px;height:44px;border-radius:50%;background:var(--lc);flex:none}\n"
".lbig b{display:block;font-size:18px}\n"
".lbig span{font-size:14px;color:var(--mute)}\n"
".sl{margin-top:22px}\n"
".sl .row{display:flex;justify-content:space-between;font-size:14px}\n"
".sl .row b{font:500 14px var(--mono)}\n"
"input[type=range]{width:100%;margin:10px 0 0;accent-color:var(--lc)}\n"
".lg{display:flex;align-items:center;gap:14px;padding:11px 12px;border-bottom:1px solid var(--line);border-left:3px solid transparent;color:var(--mute);font-size:14px}\n"
".lg:first-child{border-top:1px solid var(--line)}\n"
".lg i{width:12px;height:12px;border-radius:50%;background:var(--k);flex:none}\n"
".lg b{display:block;color:var(--ink);font-weight:600}\n"
".lg.on{border-left-color:var(--k);background:var(--panel);color:var(--ink)}\n"
"/* ---------- pins ---------- */\n"
".psum{display:flex;flex-wrap:wrap;gap:8px 26px;font-size:15px}\n"
".psum span{display:inline-flex;align-items:center;gap:8px}\n"
".psum b{font:500 15px var(--mono);color:var(--ink)}\n"
".psum .hi{color:var(--ok)}.psum .lo{color:var(--mute)}.psum .wv{color:var(--hot)}\n"
".pgrid{display:grid;grid-template-columns:repeat(auto-fill,minmax(150px,1fr));gap:8px}\n"
".pin{display:flex;align-items:center;gap:10px;min-width:0;padding:8px 8px 8px 12px;background:var(--panel);border:1px solid var(--line)}\n"
".pin.used{border-color:var(--dim)}\n"
".pin .pt{flex:1;min-width:0}\n"
".pin .pt b{display:block;font:600 14px var(--mono)}\n"
".pin .pt span{display:block;min-height:17px;font-size:12px;color:var(--mute);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}\n";

const char PAGE_04[] PROGMEM =
".pin .pv{flex:none;display:grid;place-items:center;width:32px;height:32px;border:1px solid var(--line);color:var(--mute)}\n"
".pin[data-v=\"1\"] .pv{color:var(--ok);border-color:var(--ok);background:color-mix(in srgb,var(--ok) 16%,transparent)}\n"
".pin[data-v=\"2\"] .pv{color:var(--hot);border-color:var(--hot);background:color-mix(in srgb,var(--hot) 16%,transparent);animation:pulse 1s ease-in-out infinite}\n"
"/* ---------- settings ---------- */\n"
".sub{display:flex;gap:22px;border-bottom:1px solid var(--line);margin-bottom:6px}\n"
".sub button{border:0;background:none;padding:10px 0;color:var(--mute);cursor:pointer;font-size:15px;border-bottom:3px solid transparent;margin-bottom:-1px}\n"
".sub button.on{color:var(--ink);font-weight:600;border-bottom-color:var(--lc)}\n"
".r{display:flex;align-items:center;gap:12px;padding:12px 0;border-bottom:1px solid var(--line)}\n"
".r:first-child{border-top:1px solid var(--line)}\n"
".sd{width:9px;height:9px;border-radius:50%;background:var(--dim);flex:none}\n"
".sd.ok{background:var(--ok)}.sd.bad{background:var(--hot)}\n"
".r .t{flex:1;min-width:0}\n"
".r .t b{display:block;font-weight:600;font-size:15px}\n"
".r .t span{font-size:13px;color:var(--mute)}\n"
".r .st{font-size:13px;color:var(--mute)}\n"
".r .st.ok{color:var(--ok)}.r .st.bad{color:var(--hot)}\n"
".sw{flex:none;position:relative;width:38px;height:22px;border-radius:11px;border:0;background:var(--line);cursor:pointer;padding:0;transition:background .15s}\n"
".sw::after{content:\"\";position:absolute;top:3px;left:3px;width:16px;height:16px;border-radius:50%;background:var(--bg);transition:transform .15s}\n"
".sw.on{background:var(--ok)}\n"
".sw.on::after{transform:translateX(16px)}\n"
".kv{display:flex;justify-content:space-between;gap:16px;padding:10px 0;border-bottom:1px solid var(--line);font-size:14px}\n"
".kv:first-child{border-top:1px solid var(--line)}\n"
".kv span{color:var(--mute)}\n"
".kv b{font:500 14px var(--mono);text-align:right}\n"
".wgrid{display:grid;grid-template-columns:1fr;gap:26px}\n"
"@media(min-width:760px){.wgrid{grid-template-columns:1fr 1fr;gap:26px 32px}}\n"
".wb h3{display:flex;align-items:center;gap:9px;margin:0 0 8px;font-size:15px}\n"
".wb h3 small{margin-left:auto;font-size:13px;font-weight:400;color:var(--mute)}\n"
".wb table{width:100%;border-collapse:collapse;font-size:14px}\n"
".wb th{padding:6px 0;text-align:left;font-weight:400;font-size:13px;color:var(--mute);border-bottom:1px solid var(--dim)}\n"
".wb td{padding:7px 0;border-bottom:1px solid var(--line)}\n"
".wb td:last-child,.wb th:last-child{text-align:right}\n"
".wb td:last-child{font:600 13px var(--mono)}\n"
".wb td.p:last-child{color:var(--bad)}\n"
".wb td.g:last-child{color:var(--mute)}\n"
".wb td.s:last-child{color:var(--ink)}\n";

const char PAGE_05[] PROGMEM =
".wb p{margin:8px 0 0;font-size:13px;color:var(--mute)}\n"
"/* ---------- setup form ---------- */\n"
".frm label{display:flex;justify-content:space-between;align-items:center;gap:12px;padding:10px 0;border-bottom:1px solid var(--line);font-size:15px}\n"
".frm label:first-child{border-top:1px solid var(--line)}\n"
".frm label small{display:block;font-size:12px;color:var(--mute)}\n"
".frm input,.frm select{width:100px;padding:8px;font:500 15px var(--mono);color:var(--ink);background:var(--panel);border:1px solid var(--line);border-radius:3px;text-align:right}\n"
"/* ---------- doctor ---------- */\n"
".dd{width:12px;height:12px;border-radius:50%;background:var(--dim);flex:none}\n"
".dd[data-s=\"run\"]{background:var(--lc);animation:pulse 1s ease-in-out infinite}\n"
".dd[data-s=\"ok\"]{background:var(--ok)}\n"
".dd[data-s=\"warn\"]{background:var(--hot)}\n"
".dd[data-s=\"bad\"]{background:var(--bad)}\n"
".dd[data-s=\"skip\"]{background:transparent;border:1px solid var(--dim)}\n"
".fd{display:flex;gap:12px;padding:12px 0;border-bottom:1px solid var(--line)}\n"
".fd:first-child{border-top:1px solid var(--line)}\n"
".fd .dd{margin-top:5px}\n"
".fd .tx{flex:1;min-width:0}\n"
".fd b{display:block;font-weight:600;font-size:15px}\n"
".fd .d{display:block;font-size:13px;color:var(--mute);margin-top:2px}\n"
".fd .btn{margin-top:8px;padding:7px 12px;font-size:13px}\n"
".cl{margin:0;padding-left:20px;font-size:14px;color:var(--mute)}\n"
".cl li{margin:7px 0}\n"
"</style>\n"
"</head>\n"
"<body>\n"
"<svg width=\"0\" height=\"0\" style=\"position:absolute\" aria-hidden=\"true\"><defs>\n"
"<symbol id=\"i-live\" viewBox=\"0 0 24 24\"><polyline points=\"22 12 18 12 15 21 9 3 6 12 2 12\"/></symbol>\n"
"<symbol id=\"i-rec\" viewBox=\"0 0 24 24\"><circle cx=\"12\" cy=\"12\" r=\"9\"/><circle cx=\"12\" cy=\"12\" r=\"3\" fill=\"currentColor\"/></symbol>\n"
"<symbol id=\"i-light\" viewBox=\"0 0 24 24\"><path d=\"M15 14c.2-1 .7-1.7 1.5-2.5 1-.9 1.5-2.2 1.5-3.5A6 6 0 0 0 6 8c0 1 .2 2.2 1.5 3.5.7.7 1.3 1.5 1.5 2.5\"/><path d=\"M9 18h6\"/><path d=\"M10 22h4\"/></symbol>\n"
"<symbol id=\"i-pins\" viewBox=\"0 0 24 24\"><rect x=\"4\" y=\"4\" width=\"16\" height=\"16\" rx=\"2\"/><rect x=\"9\" y=\"9\" width=\"6\" height=\"6\"/><path d=\"M15 2v2M15 20v2M2 15h2M2 9h2M20 15h2M20 9h2M9 2v2M9 20v2\"/></symbol>\n"
"<symbol id=\"i-doc\" viewBox=\"0 0 24 24\"><circle cx=\"12\" cy=\"12\" r=\"9\"/><path d=\"M12 8v8M8 12h8\"/></symbol>\n"
"<symbol id=\"i-set\" viewBox=\"0 0 24 24\"><path d=\"M4 21v-7M4 10V3M12 21v-9M12 8V3M20 21v-5M20 12V3M1 14h6M9 8h6M17 16h6\"/></symbol>\n"
"<symbol id=\"i-n\" viewBox=\"0 0 24 24\"><path d=\"M11 20A7 7 0 0 1 9.8 6.1C15.5 5 17 4.48 19 2c1 2 2 4.18 2 8 0 5.5-4.78 10-10 10Z\"/><path d=\"M2 21c0-3 1.85-5.36 5.08-6C9.5 14.52 12 13 13 12\"/></symbol>\n"
"<symbol id=\"i-p\" viewBox=\"0 0 24 24\"><path d=\"M10 2v7.31L4 20a1 1 0 0 0 .9 1.5h14.2A1 1 0 0 0 20 20l-6-10.69V2\"/><path d=\"M8.5 2h7\"/></symbol>\n"
"<symbol id=\"i-k\" viewBox=\"0 0 24 24\"><path d=\"M7 20h10\"/><path d=\"M10 20c5.5-2.5.8-6.4 3-10\"/><path d=\"M9.5 9.4c1.1.8 1.8 2.2 2.3 3.7-2 .4-3.5.4-4.8-.3-1.2-.6-2.3-1.9-3-4.2 2.8-.5 4.4 0 5.5.8z\"/><path d=\"M14.1 6a7 7 0 0 0-1.1 4c1.9-.1 3.3-.6 4.3-1.4 1-1 1.6-2.3 1.7-4.6-2.7.1-4 1-4.9 2z\"/></symbol>\n"
"<symbol id=\"i-drop\" viewBox=\"0 0 24 24\"><path d=\"M12 2.7s7 6.6 7 11.3a7 7 0 0 1-14 0c0-4.7 7-11.3 7-11.3z\"/></symbol>\n"
"<symbol id=\"i-chip\" viewBox=\"0 0 24 24\"><rect x=\"2\" y=\"6\" width=\"20\" height=\"12\" rx=\"2\"/><path d=\"M6 10h.01M10 10h.01M6 14h12\"/></symbol>\n"
"<symbol id=\"i-dl\" viewBox=\"0 0 24 24\"><path d=\"M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4\"/><polyline points=\"7 10 12 15 17 10\"/><line x1=\"12\" y1=\"15\" x2=\"12\" y2=\"3\"/></symbol>\n"
"<symbol id=\"i-trash\" viewBox=\"0 0 24 24\"><path d=\"M3 6h18\"/><path d=\"M19 6v14c0 1-1 2-2 2H7c-1 0-2-1-2-2V6\"/><path d=\"M8 6V4c0-1 1-2 2-2h4c1 0 2 1 2 2v2\"/></symbol>\n"
"<symbol id=\"i-high\" viewBox=\"0 0 24 24\"><path d=\"M12 19V5\"/><path d=\"m5 12 7-7 7 7\"/></symbol>\n"
"<symbol id=\"i-low\" viewBox=\"0 0 24 24\"><path d=\"M12 5v14\"/><path d=\"m19 12-7 7-7-7\"/></symbol>\n"
"<symbol id=\"i-wave\" viewBox=\"0 0 24 24\"><polyline points=\"2 17 6 17 6 7 11 7 11 17 16 17 16 7 22 7\"/></symbol>\n"
"<symbol id=\"i-play\" viewBox=\"0 0 24 24\"><polygon points=\"6 4 20 12 6 20 6 4\"/></symbol>\n"
"<symbol id=\"i-stop\" viewBox=\"0 0 24 24\"><rect x=\"6\" y=\"6\" width=\"12\" height=\"12\" rx=\"1\"/></symbol>\n";

const char PAGE_06[] PROGMEM =
"</defs></svg>\n"
"<nav class=\"tabs\" aria-label=\"Pages\">\n"
"<div class=\"brand\">NPK Monitor<small>ESP32-S3 board</small></div>\n"
"<a href=\"#live\" data-v=\"live\"><svg class=\"ic\"><use href=\"#i-live\"/></svg><span>Live</span></a>\n"
"<a href=\"#log\" data-v=\"log\"><svg class=\"ic\"><use href=\"#i-rec\"/></svg><span>Record</span></a>\n"
"<a href=\"#light\" data-v=\"light\"><svg class=\"ic\"><use href=\"#i-light\"/></svg><span>Light</span></a>\n"
"<a href=\"#pins\" data-v=\"pins\"><svg class=\"ic\"><use href=\"#i-pins\"/></svg><span>Pins</span></a>\n"
"<a href=\"#doctor\" data-v=\"doctor\"><svg class=\"ic\"><use href=\"#i-doc\"/></svg><span>Doctor</span></a>\n"
"<a href=\"#settings\" data-v=\"settings\"><svg class=\"ic\"><use href=\"#i-set\"/></svg><span>Settings</span></a>\n"
"</nav>\n"
"<div class=\"main\">\n"
"<header class=\"bar\">\n"
"<span class=\"t\">NPK Monitor</span>\n"
"<div class=\"c\"><span class=\"dot\" id=\"dot\"></span><span id=\"conn\">Connecting...</span></div>\n"
"<span class=\"recb\" id=\"badge\"><i></i><span id=\"badgeTxt\">Recording</span></span>\n"
"</header>\n"
"<!-- ============ LIVE ============ -->\n"
"<section class=\"view\" id=\"v-live\"><div class=\"pg\">\n"
"<div class=\"hero\"><i class=\"b1\"></i><i class=\"b2\"></i><i class=\"b3\"></i>\n"
"<div class=\"stat\"><span class=\"beacon\" id=\"orb\"></span><div><b id=\"hTitle\">Connecting...</b><span id=\"hSub\">Waiting for the ESP32.</span></div></div>\n"
"</div>\n"
"<h2 class=\"h\">Soil nutrients and moisture</h2>\n"
"<div class=\"chans\">\n"
"<div class=\"ch\" id=\"tl0\" data-s=\"off\">\n"
"<div class=\"ch-h\"><svg class=\"ic\"><use href=\"#i-n\"/></svg>Nitrogen (N)<em id=\"st0\"></em></div>\n"
"<div class=\"ch-v\"><b id=\"b0\">--</b><i>mg/kg</i></div>\n"
"<div class=\"ch-n\">&nbsp;</div>\n"
"<svg class=\"sp\" viewBox=\"0 0 100 30\" preserveAspectRatio=\"none\"><polyline id=\"sp0\" points=\"\"/></svg>\n"
"</div>\n"
"<div class=\"ch\" id=\"tl1\" data-s=\"off\">\n"
"<div class=\"ch-h\"><svg class=\"ic\"><use href=\"#i-p\"/></svg>Phosphorus (P)<em id=\"st1\"></em></div>\n"
"<div class=\"ch-v\"><b id=\"b1\">--</b><i>mg/kg</i></div>\n"
"<div class=\"ch-n\">&nbsp;</div>\n"
"<svg class=\"sp\" viewBox=\"0 0 100 30\" preserveAspectRatio=\"none\"><polyline id=\"sp1\" points=\"\"/></svg>\n"
"</div>\n"
"<div class=\"ch\" id=\"tl2\" data-s=\"off\">\n"
"<div class=\"ch-h\"><svg class=\"ic\"><use href=\"#i-k\"/></svg>Potassium (K)<em id=\"st2\"></em></div>\n"
"<div class=\"ch-v\"><b id=\"b2\">--</b><i>mg/kg</i></div>\n"
"<div class=\"ch-n\">&nbsp;</div>\n"
"<svg class=\"sp\" viewBox=\"0 0 100 30\" preserveAspectRatio=\"none\"><polyline id=\"sp2\" points=\"\"/></svg>\n"
"</div>\n"
"<div class=\"ch\" id=\"tl3\" data-s=\"off\">\n"
"<div class=\"ch-h\"><svg class=\"ic\"><use href=\"#i-drop\"/></svg>Soil moisture<em id=\"st3\"></em></div>\n"
"<div class=\"ch-v\"><b id=\"b3\">--</b><i>%</i></div>\n"
"<div class=\"ch-n\" id=\"mNote\">&nbsp;</div>\n"
"<svg class=\"sp\" viewBox=\"0 0 100 30\" preserveAspectRatio=\"none\"><polyline id=\"sp3\" points=\"\"/></svg>\n"
"</div>\n"
"<div class=\"ch\">\n"
"<div class=\"ch-h\"><svg class=\"ic\"><use href=\"#i-chip\"/></svg>Board</div>\n"
"<div class=\"facts\">\n"
"<div><span>Chip</span><b id=\"fChip\">--</b></div>\n"
"<div><span>Uptime</span><b id=\"fUp\">--</b></div>\n"
"<div><span>Free memory</span><b id=\"fHeap\">--</b></div>\n"
"<div><span>Phones connected</span><b id=\"fCli\">--</b></div>\n"
"</div>\n"
"</div>\n"
"</div>\n"
"<p class=\"note\"><span id=\"npkErr\"></span> <a href=\"#doctor\" id=\"docLink\" hidden>Open the Doctor</a></p>\n"
"<p class=\"note lastRow\">No row saved yet.</p>\n"
"</div></section>\n";

const char PAGE_07[] PROGMEM =
"<!-- ============ RECORD ============ -->\n"
"<section class=\"view\" id=\"v-log\" hidden><div class=\"pg narrow\">\n"
"<h2 class=\"h\">CSV recorder<small id=\"recSum\"></small></h2>\n"
"<div class=\"rl\"><span class=\"rd\" id=\"rd\"></span><span id=\"recTxt\">Not recording</span></div>\n"
"<p class=\"lbl\">Save one row every</p>\n"
"<div class=\"seg\" id=\"seg\">\n"
"<button data-v=\"1\">1s</button><button data-v=\"5\">5s</button><button data-v=\"10\">10s</button><button data-v=\"30\">30s</button><button data-v=\"60\">1m</button><button data-v=\"300\">5m</button>\n"
"</div>\n"
"<div style=\"margin-top:18px\"><button class=\"btn pri block\" id=\"recBtn\"></button></div>\n"
"<div class=\"acts\">\n"
"<a class=\"btn\" href=\"/log.csv\" download=\"npk_log.csv\"><svg class=\"ic\"><use href=\"#i-dl\"/></svg>Download CSV</a>\n"
"<button class=\"btn\" id=\"clrBtn\"><svg class=\"ic\"><use href=\"#i-trash\"/></svg>Clear log</button>\n"
"<a class=\"btn\" id=\"prevBtn\" href=\"/log_prev.csv\" download=\"npk_log_previous.csv\" hidden><svg class=\"ic\"><use href=\"#i-dl\"/></svg>Previous log</a>\n"
"</div>\n"
"<div class=\"stats\"><div><span>Rows</span><b id=\"rRows\">0</b></div><div><span>File size</span><b id=\"rSize\">0 KB</b></div></div>\n"
"<p class=\"note lastRow\">No row saved yet.</p>\n"
"<p class=\"note\" id=\"clockNote\"></p>\n"
"</div></section>\n"
"<!-- ============ STATUS LIGHT ============ -->\n"
"<section class=\"view\" id=\"v-light\" hidden><div class=\"pg narrow\">\n"
"<h2 class=\"h\">Status light<small>Board RGB LED on GPIO <span id=\"ledPin\">--</span></small></h2>\n"
"<div class=\"lbig\"><span class=\"ld\" id=\"lDot\"></span><div><b id=\"lColor\">--</b><span id=\"lMeaning\"></span></div></div>\n"
"<div class=\"sl\">\n"
"<div class=\"row\"><span>Brightness</span><b id=\"lightVal\"></b></div>\n"
"<input type=\"range\" id=\"lightSl\" min=\"0\" max=\"100\" aria-label=\"Brightness\">\n"
"</div>\n"
"<h2 class=\"h\">What the colours mean</h2>\n"
"<div id=\"leg\"></div>\n"
"<p class=\"hint\">If the LED stays dark, set the LED pin to 38 in Settings > Setup (older DevKitC boards).</p>\n"
"</div></section>\n"
"<!-- ============ PINS ============ -->\n"
"<section class=\"view\" id=\"v-pins\" hidden><div class=\"pg\">\n"
"<h2 class=\"h\">Pin states<small id=\"pinTime\"></small></h2>\n"
"<div class=\"psum\" id=\"pinSum\"></div>\n"
"<h2 class=\"h\">Used by this project</h2>\n"
"<div class=\"pgrid\" id=\"pinUsed\"></div>\n"
"<h2 class=\"h\">Other GPIOs</h2>\n"
"<div class=\"pgrid\" id=\"pinOther\"></div>\n"
"<p class=\"hint\">Read only. Arrow up: the pin is high (3.3 V). Arrow down: the pin is low (0 V). Square wave: the pin is switching many times a second (RS485 data, LED data) or floating. GPIO 19 and 20 (USB) and GPIO 26 to 37 (flash and PSRAM) are not listed. The moisture pin carries an analog level, so its high/low state only shows which side of 1.65 V it is on.</p>\n"
"</div></section>\n"
"<!-- ============ DOCTOR ============ -->\n"
"<section class=\"view\" id=\"v-doctor\" hidden><div class=\"pg narrow\">\n"
"<h2 class=\"h\">Doctor<small>tests the NPK sensor and the moisture sensor</small></h2>\n"
"<div class=\"lbig\"><span class=\"ld\" id=\"dvDot\" style=\"background:var(--dim)\"></span><div><b id=\"dvTitle\">Ready to test</b><span id=\"dvSub\">Press Start. It takes about 20 seconds. Live readings pause while it runs.</span></div></div>\n"
"<div style=\"margin-top:14px\"><button class=\"btn pri block\" id=\"docBtn\">Start the Doctor</button></div>\n"
"<h2 class=\"h\">Current settings<small><a href=\"#settings\" id=\"goSetup\">Change</a></small></h2>\n"
"<div id=\"docCfg\"></div>\n"
"<h2 class=\"h\">Tests</h2>\n"
"<div id=\"docSteps\"></div>\n"
"<h2 class=\"h\">Findings</h2>\n"
"<div id=\"docFind\"><p class=\"hint\">Nothing yet. Press Start.</p></div>\n"
"<h2 class=\"h\">Quick checklist</h2>\n"
"<ol class=\"cl\">\n"
"<li>NPK: RS485 A goes to sensor A, B goes to sensor B. If unsure, swap them.</li>\n"
"<li>NPK: sensor V+ goes to the 5V pin (or a 9-24 V supply). Sensor GND goes to ESP32 GND.</li>\n"
"<li>NPK: RS485 module VCC goes to 3V3 and its GND to ESP32 GND.</li>\n"
"<li>NPK: RO goes to the RX GPIO, DI goes to the TX GPIO. DE and RE are tied together on the DE/RE GPIO.</li>\n"
"<li>Moisture: VCC goes to 3V3, GND to GND, AOUT to the moisture GPIO (must be GPIO 1 to 10).</li>\n"
"<li>Moisture: push the probe in only up to the line. Do not let water reach the electronics.</li>\n"
"<li>Most NPK sensors use 9600 baud and address 1.</li>\n"
"</ol>\n"
"</div></section>\n"
"<!-- ============ SETTINGS ============ -->\n"
"<section class=\"view\" id=\"v-settings\" hidden><div class=\"pg\">\n"
"<div class=\"sub\" id=\"sub\"><button class=\"on\" data-t=\"dev\">Devices</button><button data-t=\"wire\">Wiring</button><button data-t=\"cfg\">Setup</button></div>\n"
"<div id=\"p-dev\">\n"
"<h2 class=\"h\">Sensors<small id=\"devCount\"></small></h2>\n"
"<div id=\"devList\"></div>\n"
"<p class=\"hint\">Switch a sensor off if it is not connected, so it no longer changes the light colour.</p>\n"
"<h2 class=\"h\">Board</h2>\n"
"<div id=\"sysList\"></div>\n"
"<h2 class=\"h\">Status limits</h2>\n"
"<div id=\"limList\"></div>\n"
"<p class=\"hint\">Green is good, orange is high, red is too high. Red also turns the board LED red.</p>\n"
"</div>\n"
"<div id=\"p-wire\" hidden>\n"
"<p class=\"hint\" style=\"margin:10px 0 18px\">These pin numbers always match your current settings (Settings > Setup).</p>\n"
"<div class=\"wgrid\" id=\"wiring\"></div>\n"
"<p class=\"hint\">GPIOs are 3.3 V only. Never connect a GPIO to 5 V. The RS485 module must be a 3.3 V type (or powered from 3V3).</p>\n"
"</div>\n"
"<div id=\"p-cfg\" hidden>\n"
"<h2 class=\"h\">Pins and serial settings<small>saved in the ESP32</small></h2>\n"
"<div class=\"frm\" id=\"cfgForm\">\n"
"<label><span>RS485 RX<small>ESP32 receive, wire from RO</small></span><input type=\"number\" id=\"cRx\" min=\"0\" max=\"48\" inputmode=\"numeric\"></label>\n"
"<label><span>RS485 TX<small>ESP32 transmit, wire to DI</small></span><input type=\"number\" id=\"cTx\" min=\"0\" max=\"48\" inputmode=\"numeric\"></label>\n"
"<label><span>DE + RE<small>direction pin, DE and RE tied</small></span><input type=\"number\" id=\"cDe\" min=\"0\" max=\"48\" inputmode=\"numeric\"></label>\n"
"<label><span>Status LED<small>onboard RGB: 48 or 38</small></span><input type=\"number\" id=\"cLed\" min=\"0\" max=\"48\" inputmode=\"numeric\"></label>\n"
"<label><span>Baud rate<small>most NPK sensors use 9600</small></span><select id=\"cBaud\"><option>1200</option><option>2400</option><option>4800</option><option>9600</option><option>19200</option><option>38400</option><option>57600</option><option>115200</option></select></label>\n"
"<label><span>Slave address<small>factory default is 1</small></span><input type=\"number\" id=\"cAddr\" min=\"1\" max=\"247\" inputmode=\"numeric\"></label>\n"
"<label><span>Moisture AOUT pin<small>must be GPIO 1 to 10 (ADC1)</small></span><input type=\"number\" id=\"cMo\" min=\"1\" max=\"10\" inputmode=\"numeric\"></label>\n"
"<label><span>Moisture DRY value<small>raw reading with the probe in air</small></span><input type=\"number\" id=\"cDry\" min=\"0\" max=\"4095\" inputmode=\"numeric\"></label>\n"
"<label><span>Moisture WET value<small>raw reading with the probe in water</small></span><input type=\"number\" id=\"cWet\" min=\"0\" max=\"4095\" inputmode=\"numeric\"></label>\n"
"</div>\n"
"<div class=\"acts\"><button class=\"btn pri\" id=\"cSave\">Save</button><button class=\"btn\" id=\"cSwap\">Swap RX / TX</button><button class=\"btn\" id=\"cReset\">Reset to defaults</button></div>\n"
"<p class=\"note\" id=\"cfgMsg\"></p>\n"
"<h2 class=\"h\">Moisture calibration<small id=\"calLive\"></small></h2>\n"
"<p class=\"hint\" style=\"margin-top:0\">1) Hold the probe in the air and press Set DRY. 2) Put it in a glass of water up to the white line and press Set WET. The values are saved at once.</p>\n"
"<div class=\"acts\"><button class=\"btn\" id=\"calDry\">Set DRY now</button><button class=\"btn\" id=\"calWet\">Set WET now</button></div>\n"
"<p class=\"hint\">Changes apply at once and are kept after a reboot. To change the defaults in the sketch instead, edit the #define lines at the top.</p>\n"
"</div>\n"
"</div></section>\n"
"</div>\n";

const char PAGE_08[] PROGMEM =
"<script>\n"
"(function () {\n"
"'use strict';\n"
"const $ = function (id) { return document.getElementById(id); };\n"
"let recOn = false, iv = 5, lastD = null, view = 'live', pinsBuilt = false, wiresBuilt = false;\n"
"let docBusy = false, cfgDirty = false, pinKey = '', docF = [];\n"
"const pinEls = {};\n"
"const H = [[], [], [], []], HN = 120;\n"
"const NAMES = ['Nitrogen', 'Phosphorus', 'Potassium'];\n"
"const MODES = [\n"
"{ n: 'All readings OK',    c: '#3ddc84', a: '' },\n"
"{ n: '1 reading failed',   c: '#ffbe00', a: '' },\n"
"{ n: '2 readings failed',  c: '#ff6a1a', a: '' },\n"
"{ n: 'NPK sensor not found', c: '#c84dff', a: 'a-slow' },\n"
"{ n: 'Alert',              c: '#ff2d3a', a: 'a-blink' },\n"
"{ n: 'Storage full',       c: '#2d8cff', a: 'a-fast' }\n"
"];\n"
"const LEGEND = [\n"
"{ id: '0', n: 'Green',            d: 'All readings are OK',                   c: '#3ddc84', a: '' },\n"
"{ id: 'b', n: 'Green, breathing', d: 'All OK and the recorder is running',    c: '#3ddc84', a: 'a-breathe' },\n"
"{ id: '1', n: 'Yellow',           d: '1 reading failed (NPK or moisture)',    c: '#ffbe00', a: '' },\n"
"{ id: '2', n: 'Orange',           d: '2 or more readings failed',             c: '#ff6a1a', a: '' },\n"
"{ id: '3', n: 'Purple, pulsing',  d: 'NPK sensor is not answering',           c: '#c84dff', a: 'a-slow' },\n"
"{ id: '4', n: 'Red, blinking',    d: 'An NPK value is above the limit',       c: '#ff2d3a', a: 'a-blink' },\n"
"{ id: '5', n: 'Blue, fast blink', d: 'CSV storage is full',                   c: '#2d8cff', a: 'a-fast' }\n"
"];\n"
"$('leg').innerHTML = LEGEND.map(function (l) {\n"
"return '<div class=\"lg\" id=\"lg' + l.id + '\" style=\"--k:' + l.c + '\"><i class=\"' + l.a + '\"></i><span><b>' + l.n + '</b>' + l.d + '</span></div>';\n"
"}).join('');\n"
"/* ---------- helpers ---------- */\n"
"async function api(path, ms) {\n"
"const ctl = new AbortController();\n"
"const timer = setTimeout(function () { ctl.abort(); }, ms || 4000);\n"
"try {\n"
"const r = await fetch(path, { signal: ctl.signal, cache: 'no-store' });\n"
"return await r.json();\n"
"} finally { clearTimeout(timer); }\n"
"}\n"
"function num(x, d) { return (x === null || x === undefined || isNaN(x)) ? '--' : Number(x).toFixed(d); }\n"
"function fmtUp(s) {\n"
"const h = Math.floor(s / 3600), m = Math.floor((s % 3600) / 60), x = s % 60;\n"
"if (h > 0) return h + 'h ' + m + 'm';\n"
"if (m > 0) return m + 'm ' + x + 's';\n"
"return x + 's';\n"
"}\n"
"function fmtIv(s) { return s < 60 ? s + ' s' : (s / 60) + ' min'; }\n"
"function push(k, v) {\n"
"if (v === null || v === undefined || isNaN(v)) return;\n"
"const a = H[k];\n"
"a.push(v);\n"
"if (a.length > HN) a.shift();\n"
"}\n"
"function spark(id, k) {\n"
"const a = H[k], pl = $(id);\n"
"if (a.length < 2) { pl.setAttribute('points', ''); return; }\n"
"let lo = Math.min.apply(null, a), hi = Math.max.apply(null, a);\n"
"const pad = (hi - lo) || 1;\n"
"lo -= pad * 0.2; hi += pad * 0.2;\n"
"const step = 100 / (HN - 1), n = a.length, pts = [];\n"
"for (let i = 0; i < n; i++) {\n"
"const x = 100 - (n - 1 - i) * step;\n"
"const y = 29 - ((a[i] - lo) / (hi - lo)) * 28;\n"
"pts.push(x.toFixed(1) + ',' + y.toFixed(1));\n"
"}\n"
"pl.setAttribute('points', pts.join(' '));\n"
"}\n"
"function tile(id, stId, state, label) {\n"
"$(id).setAttribute('data-s', state);\n"
"const em = $(stId);\n"
"if (state === 'off') em.textContent = label; else em.innerHTML = '<i></i>' + label;\n"
"}\n"
"// grade: [0 good | 1 warning | 2 bad, label]  ->  green, orange, red\n"
"function grade(id, stId, g) { tile(id, stId, ['good', 'warn', 'bad'][g[0]], g[1]); }\n"
"function setHtml(el, html) { if (el._h !== html) { el._h = html; el.innerHTML = html; } }\n"
"function ic(n) { return '<svg class=\"ic\"><use href=\"#i-' + n + '\"/></svg>'; }\n"
"function kv(k, v) { return '<div class=\"kv\"><span>' + k + '</span><b>' + v + '</b></div>'; }\n"
"function devRow(name, sub, txt, cls, key, on) {\n"
"const sw = key ? '<button class=\"sw' + (on ? ' on' : '') + '\" role=\"switch\" aria-checked=\"' + (on ? 'true' : 'false') +\n"
"'\" aria-label=\"Expect ' + name + '\" data-k=\"' + key + '\"></button>' : '';\n"
"return '<div class=\"r\"><span class=\"sd ' + cls + '\"></span><div class=\"t\"><b>' + name + '</b><span>' + sub +\n"
"'</span></div><span class=\"st ' + cls + '\">' + txt + '</span>' + sw + '</div>';\n"
"}\n"
"function markIv(v) {\n"
"const kids = $('seg').children;\n"
"for (let i = 0; i < kids.length; i++) kids[i].className = (+kids[i].getAttribute('data-v') === v) ? 'on' : '';\n"
"}\n"
"function setIv(v) { if (!recOn) { iv = v; markIv(v); } }\n";

const char PAGE_09[] PROGMEM =
"/* ---------- wiring (built from the pin numbers the firmware reports) ---------- */\n"
"function buildWiring(P) {\n"
"const G = function (n) { return 'GPIO ' + n; };\n"
"const W = [\n"
"{ id: 'rs', name: 'RS485 module', bus: 'UART',\n"
"rows: [['VCC', '3V3', 'p'], ['GND', 'GND', 'g'], ['RO / RXD', G(P.rx), 's'], ['DI / TXD', G(P.tx), 's'], ['DE + RE', G(P.de), 's'], ['A', 'Sensor A', 's'], ['B', 'Sensor B', 's']],\n"
"note: 'RO goes to GPIO ' + P.rx + ' (ESP32 receive) and DI goes to GPIO ' + P.tx + ' (ESP32 transmit). Tie DE and RE together and connect them to GPIO ' + P.de + '. A module with only RXD and TXD has no DE/RE wire. Swap A and B if the sensor does not answer.' },\n"
"{ id: 'npk', name: 'NPK soil sensor', bus: 'RS485 Modbus',\n"
"rows: [['V+ (5-24 V)', '5V pin', 'p'], ['GND', 'GND', 'g'], ['A', 'Module A', 's'], ['B', 'Module B', 's']],\n"
"note: 'Power it from the ESP32 5V pin (USB-C 5 V) or from its own 9-24 V supply. Always join the sensor GND to the ESP32 GND.' },\n"
"{ id: 'moist', name: 'Soil moisture sensor V2', bus: 'Analog (ADC1)',\n"
"rows: [['VCC', '3V3', 'p'], ['GND', 'GND', 'g'], ['AOUT', G(P.mo), 's']],\n"
"note: 'Power it from 3V3 so the signal never goes above 3.3 V. AOUT must be on GPIO 1 to 10 (ADC1). Push the probe in only up to the white line.' },\n"
"{ id: 'led', name: 'Status LED', bus: 'Built in',\n"
"rows: [['RGB LED', G(P.led), 's']],\n"
"note: 'No wiring needed. On older boards use GPIO 38.' }\n"
"];\n"
"$('wiring').innerHTML = W.map(function (w) {\n"
"let rows = '';\n"
"w.rows.forEach(function (p) { rows += '<tr><td class=\"' + p[2] + '\">' + p[0] + '</td><td class=\"' + p[2] + '\">' + p[1] + '</td></tr>'; });\n"
"return '<div class=\"wb\"><h3><span class=\"sd\" id=\"wd-' + w.id + '\"></span>' + w.name + '<small>' + w.bus + '</small></h3>' +\n"
"'<table><thead><tr><th>Device pin</th><th>Connect to</th></tr></thead><tbody>' + rows + '</tbody></table><p>' + w.note + '</p></div>';\n"
"}).join('');\n"
"wiresBuilt = true;\n"
"}\n"
"/* ---------- pins ---------- */\n"
"const NOTE = { 0: 'BOOT button', 3: 'Strapping pin', 43: 'UART0 TX', 44: 'UART0 RX', 45: 'Strapping pin', 46: 'Strapping pin' };\n"
"function roleMap(P) {\n"
"const r = {};\n"
"r[P.rx] = 'RS485 in (RO)';\n"
"r[P.tx] = 'RS485 out (DI)';\n"
"r[P.de] = 'RS485 DE + RE';\n"
"r[P.led] = 'Status RGB LED';\n"
"r[P.mo] = 'Moisture AOUT';\n"
"return r;\n"
"}\n"
"function renderPins(data) {\n"
"const P = lastD && lastD.pin;\n"
"if (!P || !data || !data.p) return;\n"
"if (!pinsBuilt) {\n"
"const roles = roleMap(P);\n"
"const used = [], other = [];\n"
"data.p.forEach(function (x) {\n"
"const n = x[0], role = roles[n] || '';\n"
"const el = document.createElement('div');\n"
"el.className = 'pin' + (role ? ' used' : '');\n"
"el.innerHTML = '<div class=\"pt\"><b>GPIO ' + n + '</b><span>' + (role || NOTE[n] || '') + '</span></div>' +\n"
"'<span class=\"pv\"><svg class=\"ic\"><use href=\"#i-low\"/></svg></span>';\n"
"pinEls[n] = { el: el, use: el.querySelector('use') };\n"
"(role ? used : other).push(el);\n"
"});\n"
"used.forEach(function (e) { $('pinUsed').appendChild(e); });\n"
"other.forEach(function (e) { $('pinOther').appendChild(e); });\n"
"pinsBuilt = true;\n"
"}\n"
"const c = [0, 0, 0], icon = ['low', 'high', 'wave'], word = ['low', 'high', 'switching'];\n"
"data.p.forEach(function (x) {\n"
"const e = pinEls[x[0]];\n"
"if (!e) return;\n"
"e.el.setAttribute('data-v', x[1]);\n"
"e.el.setAttribute('title', 'GPIO ' + x[0] + ' ' + word[x[1]]);\n"
"e.el.setAttribute('aria-label', 'GPIO ' + x[0] + ' ' + word[x[1]]);\n"
"e.use.setAttribute('href', '#i-' + icon[x[1]]);\n"
"c[x[1]]++;\n"
"});\n"
"$('pinSum').innerHTML =\n"
"'<span class=\"hi\" title=\"High\">' + ic('high') + '<b>' + c[1] + '</b></span>' +\n"
"'<span class=\"lo\" title=\"Low\">' + ic('low') + '<b>' + c[0] + '</b></span>' +\n"
"'<span class=\"wv\" title=\"Switching\">' + ic('wave') + '<b>' + c[2] + '</b></span>';\n"
"$('pinTime').textContent = 'Updated ' + new Date().toLocaleTimeString();\n"
"}\n"
"function fillCfg(d) {\n"
"$('cRx').value = d.pin.rx;\n"
"$('cTx').value = d.pin.tx;\n"
"$('cDe').value = d.pin.de;\n"
"$('cLed').value = d.pin.led;\n"
"$('cBaud').value = d.baud;\n"
"$('cAddr').value = d.addr;\n"
"$('cMo').value = d.pin.mo;\n"
"$('cDry').value = d.cal.dry;\n"
"$('cWet').value = d.cal.wet;\n"
"}\n";

const char PAGE_10[] PROGMEM =
"/* ---------- main render ---------- */\n"
"function render(d) {\n"
"lastD = d;\n"
"const q = d.npk, r = d.rec;\n"
"const mo = d.moist || { ok: false, raw: 0, pct: 0, err: '' };\n"
"const ex = d.exp || { n: 1, m: 1 };\n"
"const exm = (ex.m === undefined) ? 1 : ex.m;\n"
"const L = Object.assign({ mg: 1500, wmg: 1000 }, d.lim || {});\n"
"const lt = d.light || { mode: 0, pw: 30, al: 0 };\n"
"const al = lt.al || 0;\n"
"const pk = JSON.stringify(d.pin);\n"
"if (pk !== pinKey) {\n"
"pinKey = pk; wiresBuilt = false; pinsBuilt = false;\n"
"$('pinUsed').innerHTML = ''; $('pinOther').innerHTML = '';\n"
"Object.keys(pinEls).forEach(function (k) { delete pinEls[k]; });\n"
"}\n"
"if (d.pin && !wiresBuilt) buildWiring(d.pin);\n"
"$('ledPin').textContent = d.pin.led;\n"
"if (!cfgDirty) fillCfg(d);\n"
"// NPK readings\n"
"const vals = [q.n, q.p, q.k], oks = [q.okn, q.okp, q.okk];\n"
"let nOk = 0;\n"
"for (let i = 0; i < 3; i++) {\n"
"const ok = !!oks[i];\n"
"if (ok) nOk++;\n"
"push(i, ok ? vals[i] : null);\n"
"$('b' + i).textContent = ok ? num(vals[i], 0) : '--';\n"
"if (ok) grade('tl' + i, 'st' + i, ((al >> i) & 1) ? [2, 'Too high'] : (vals[i] > L.wmg ? [1, 'High'] : [0, 'Good']));\n"
"else tile('tl' + i, 'st' + i, 'off', ex.n ? 'No sensor' : 'Not in use');\n"
"spark('sp' + i, i);\n"
"}\n"
"// moisture reading\n"
"push(3, mo.ok ? mo.pct : null);\n"
"$('b3').textContent = mo.ok ? num(mo.pct, 0) : '--';\n"
"if (mo.ok) grade('tl3', 'st3', mo.pct < 20 ? [1, 'Dry'] : (mo.pct > 85 ? [1, 'Very wet'] : [0, 'Good']));\n"
"else tile('tl3', 'st3', 'off', exm ? 'No sensor' : 'Not in use');\n"
"spark('sp3', 3);\n"
"$('mNote').textContent = mo.ok ? ('Raw value ' + mo.raw) : ((exm && mo.err) ? mo.err : '\\u00a0');\n"
"let em = '';\n"
"if (ex.n && nOk === 0) em = 'No NPK sensor found. ' + (q.err || '');\n"
"else if (ex.n && q.err) em = 'NPK sensor: ' + q.err;\n"
"if (exm && !mo.ok) em += ' No moisture sensor found.';\n"
"$('npkErr').textContent = em;\n"
"$('docLink').hidden = !((ex.n && nOk < 3) || (exm && !mo.ok));\n"
"$('fChip').textContent = d.chip;\n"
"$('fUp').textContent = fmtUp(d.up);\n"
"$('fHeap').textContent = Math.round(d.heap / 1024) + ' KB';\n"
"$('fCli').textContent = d.clients;\n"
"$('calLive').textContent = 'Live raw: ' + (mo.ok ? mo.raw : '--');\n"
"const lrt = r.rows > 0 ? r.rows + ' rows saved.' : 'No row saved yet.';\n"
"document.querySelectorAll('.lastRow').forEach(function (e) { e.textContent = lrt; });\n"
"// recorder\n"
"recOn = !!r.on;\n"
"$('rd').className = 'rd' + (recOn ? ' on' : '');\n"
"$('badge').className = 'recb' + (recOn ? ' on' : '');\n"
"$('badgeTxt').textContent = 'Recording, ' + r.rows + ' rows';\n"
"let t = recOn ? 'Recording every ' + fmtIv(r.iv) : 'Not recording';\n"
"if (r.full) t = 'Storage full. Download the file, then clear it.';\n"
"if (!r.fs) t = 'Flash storage unavailable. Recording is off.';\n"
"$('recTxt').textContent = t;\n"
"$('recSum').textContent = recOn ? 'Recording' : '';\n"
"setHtml($('recBtn'), ic(recOn ? 'stop' : 'play') + (recOn ? 'Stop recording' : 'Start recording'));\n"
"$('recBtn').className = 'btn block ' + (recOn ? 'stop' : 'pri');\n"
"$('seg').className = 'seg' + (recOn ? ' lock' : '');\n"
"markIv(recOn ? r.iv : iv);\n"
"$('rRows').textContent = r.rows;\n"
"$('rSize').textContent = (r.size / 1024).toFixed(1) + ' KB';\n"
"$('prevBtn').hidden = !r.prev;\n"
"$('clockNote').textContent = r.synced ? 'Clock set from your phone.' : 'Clock not set yet. Rows will show uptime instead of the date.';\n"
"// devices\n"
"const sN = nOk > 0 ? 'ok' : (ex.n ? 'bad' : 'off');\n"
"const txt = sN === 'ok' ? (nOk + ' of 3 readings') : (sN === 'bad' ? 'Not detected' : 'Not in use');\n"
"const sM = mo.ok ? 'ok' : (exm ? 'bad' : 'off');\n"
"const txtM = sM === 'ok' ? (num(mo.pct, 0) + ' %') : (sM === 'bad' ? 'Not detected' : 'Not in use');\n"
"let h = devRow('NPK soil sensor', 'RS485 Modbus, ' + d.baud + ' baud, address ' + d.addr, txt, sN, 'n', ex.n);\n"
"h += devRow('Soil moisture sensor V2', 'Analog, GPIO ' + d.pin.mo, txtM, sM, 'm', exm);\n"
"h += devRow('Status LED', 'Onboard RGB, GPIO ' + d.pin.led, 'Built in', 'ok');\n"
"setHtml($('devList'), h);\n"
"const expN = (ex.n ? 1 : 0) + (exm ? 1 : 0);\n"
"const gotN = (ex.n && nOk > 0 ? 1 : 0) + (exm && mo.ok ? 1 : 0);\n"
"$('devCount').textContent = expN === 0 ? 'none expected' : (gotN + ' of ' + expN + ' sensors found');\n"
"if (wiresBuilt) {\n"
"$('wd-rs').className = 'sd ' + sN;\n"
"$('wd-npk').className = 'sd ' + sN;\n"
"$('wd-moist').className = 'sd ' + sM;\n"
"$('wd-led').className = 'sd ok';\n"
"}\n"
"setHtml($('sysList'),\n"
"kv('Wi-Fi network', d.ssid) + kv('Address', d.ip) + kv('Phones connected', d.clients) +\n"
"kv('Chip', d.chip) + kv('Uptime', fmtUp(d.up)) + kv('Free memory', Math.round(d.heap / 1024) + ' KB'));\n"
"setHtml($('limList'),\n"
"kv('Nitrogen, phosphorus, potassium', 'high above ' + num(L.wmg, 0) + ', too high above ' + num(L.mg, 0) + ' mg/kg') +\n"
"kv('Soil moisture', 'dry below 20 %, very wet above 85 %'));\n"
"setHtml($('docCfg'),\n"
"kv('RS485 RX (wire from RO)', 'GPIO ' + d.pin.rx) + kv('RS485 TX (wire to DI)', 'GPIO ' + d.pin.tx) +\n"
"kv('DE + RE', 'GPIO ' + d.pin.de) + kv('Baud rate', d.baud) + kv('Slave address', d.addr) +\n"
"kv('Moisture AOUT', 'GPIO ' + d.pin.mo) + kv('Moisture DRY / WET', d.cal.dry + ' / ' + d.cal.wet));\n"
"// status light + banner\n"
"const md = Math.min(lt.mode, MODES.length - 1), M = MODES[md];\n"
"const breathing = (md === 0 && recOn);\n"
"document.documentElement.style.setProperty('--lc', M.c);\n"
"$('orb').className = 'beacon ' + (breathing ? 'a-breathe' : M.a);\n"
"$('lDot').className = 'ld ' + (breathing ? 'a-breathe' : M.a);\n"
"const why = [];\n"
"for (let i = 0; i < 3; i++) if ((al >> i) & 1) why.push(NAMES[i].toLowerCase());\n"
"let sub = 'Everything is connected and in range.';\n"
"if (md === 0 && !ex.n && !exm) sub = 'No sensor is expected. Switch one on in Settings.';\n"
"if (md === 0 && recOn) sub = 'All good, and recording.';\n"
"if (md >= 1 && md <= 2) sub = 'Some readings are missing. Open the Doctor tab.';\n"
"if (md === 3) sub = 'No answer from the NPK sensor. Open the Doctor tab.';\n"
"if (md === 4) sub = 'Check ' + why.join(', ') + ' (above ' + num(L.mg, 0) + ' mg/kg).';\n"
"if (md === 5) sub = 'Download the CSV file, then clear it.';\n"
"$('hTitle').textContent = M.n;\n"
"$('hSub').textContent = sub;\n"
"const key = breathing ? 'b' : String(md);\n"
"LEGEND.forEach(function (l) { $('lg' + l.id).className = 'lg' + (l.id === key ? ' on' : ''); });\n"
"const lg = LEGEND.filter(function (l) { return l.id === key; })[0];\n"
"$('lColor').textContent = lg.n;\n"
"$('lMeaning').textContent = lg.d;\n"
"if (document.activeElement !== $('lightSl')) {\n"
"$('lightSl').value = lt.pw;\n"
"$('lightVal').textContent = lt.pw + '%';\n"
"}\n"
"}\n";

const char PAGE_11[] PROGMEM =
"/* ---------- Doctor ---------- */\n"
"const STEPS = [\n"
"['Settings check', 'Pins, baud rate, address and calibration make sense'],\n"
"['Pin signals', 'DE/RE switches, TX and RX idle levels'],\n"
"['Baud rate scan', 'Asks the NPK sensor at every common speed'],\n"
"['RX / TX swap test', 'Only if the NPK sensor was silent'],\n"
"['Address scan', 'Only if the NPK sensor was silent'],\n"
"['Read test', 'Reads N, P and K nine times'],\n"
"['Moisture sensor', 'Is a sensor on the AOUT wire, and is the signal steady?']\n"
"];\n"
"const COL = { ok: '#3ddc84', warn: '#ffb020', bad: '#ff4d5a', run: '#2d8cff', idle: '#5b6975' };\n"
"$('docSteps').innerHTML = STEPS.map(function (s, i) {\n"
"return '<div class=\"r\"><span class=\"dd\" id=\"ds' + i + '\" data-s=\"pend\"></span><div class=\"t\"><b>' + s[0] + '</b><span id=\"dt' + i + '\">' + s[1] + '</span></div></div>';\n"
"}).join('');\n"
"function dstep(i, s, txt) {\n"
"$('ds' + i).setAttribute('data-s', s);\n"
"if (txt) $('dt' + i).textContent = txt;\n"
"}\n"
"function setVerdict(k, t, s) {\n"
"$('dvDot').style.background = COL[k];\n"
"$('dvTitle').textContent = t;\n"
"$('dvSub').textContent = s;\n"
"}\n"
"function showFind(F) {\n"
"docF = F;\n"
"if (!F.length) { $('docFind').innerHTML = '<p class=\"hint\">Nothing yet. Press Start.</p>'; return; }\n"
"$('docFind').innerHTML = F.map(function (f, i) {\n"
"return '<div class=\"fd\"><span class=\"dd\" data-s=\"' + f.s + '\"></span><div class=\"tx\"><b>' + f.t + '</b><span class=\"d\">' + f.d + '</span>' +\n"
"(f.fix ? '<button class=\"btn\" data-fix=\"' + i + '\">' + f.fix.label + '</button>' : '') + '</div></div>';\n"
"}).join('');\n"
"}\n"
"function dc(q) { return api('/api/doctor?' + q, 25000); }\n"
"function pass(F, t, d) { F.push({ s: 'ok', t: t, d: d }); }\n"
"async function runDoctor() {\n"
"if (docBusy) return;\n"
"docBusy = true;\n"
"$('docBtn').disabled = true;\n"
"$('docBtn').textContent = 'Testing...';\n"
"const F = [];\n"
"for (let i = 0; i < STEPS.length; i++) dstep(i, 'pend', STEPS[i][1]);\n"
"showFind(F);\n"
"setVerdict('run', 'Testing...', 'Keep the Wi-Fi connected and do not touch the wires.');\n"
"try {\n"
"// 1. settings\n"
"dstep(0, 'run');\n"
"const s0 = await dc('s=0');\n"
"const c = s0.cfg;\n"
"let w = 'ok';\n"
"if (!s0.iss.length) pass(F, 'Settings are valid', 'RX GPIO ' + c.rx + ', TX GPIO ' + c.tx + ', DE/RE GPIO ' + c.de + ', ' + c.baud + ' baud, address ' + c.addr + ', moisture GPIO ' + c.mo + '.');\n"
"s0.iss.forEach(function (x) {\n"
"const bad = x[0] >= 2;\n"
"if (bad) w = 'bad'; else if (w === 'ok') w = 'warn';\n"
"F.push({ s: bad ? 'bad' : 'warn', t: bad ? 'Setting problem' : 'Setting warning', d: x[1] });\n"
"});\n"
"dstep(0, w, w === 'ok' ? 'Settings are valid' : 'See the findings');\n"
"showFind(F);\n"
"// 2. pin signals\n"
"dstep(1, 'run');\n"
"const s1 = await dc('s=1');\n"
"w = 'ok';\n"
"if (s1.de[0] === 1 && s1.de[1] === 0) pass(F, 'DE/RE pin switches correctly', 'GPIO ' + c.de + ' follows high and low.');\n"
"else { w = 'bad'; F.push({ s: 'bad', t: 'DE/RE pin does not switch', d: 'GPIO ' + c.de + ' read high=' + s1.de[0] + ' and low=' + s1.de[1] + ' (1 is high, 0 is low, 2 is noisy). The wire may touch GND or 3V3, or it is on the wrong GPIO.' }); }\n"
"if (s1.tx === 0) { w = 'bad'; F.push({ s: 'bad', t: 'TX pin is stuck low', d: 'GPIO ' + c.tx + ' should idle high. The wire may touch GND, or two outputs are fighting on it.' }); }\n"
"else if (s1.tx === 2) { if (w === 'ok') w = 'warn'; F.push({ s: 'warn', t: 'TX pin is noisy while idle', d: 'GPIO ' + c.tx + ' should be steady. Check that nothing else drives this wire.' }); }\n"
"else pass(F, 'TX pin idles high', 'GPIO ' + c.tx + ' is ready to send.');\n"
"if (s1.rx === 1) pass(F, 'RX line idles high', 'GPIO ' + c.rx + ' is quiet and ready to listen.');\n"
"else { if (w === 'ok') w = 'warn'; F.push({ s: 'warn', t: s1.rx === 0 ? 'RX line is low while idle' : 'RX line is noisy while idle', d: 'GPIO ' + c.rx + (s1.rx === 0 ? ' reads low. Fine on some modules, but if every test fails check the module VCC (3V3), GND and the RO wire.' : ' is switching. A loose RO wire or a module that is streaming data can cause this.') }); }\n"
"dstep(1, w, w === 'ok' ? 'Signals look normal' : 'See the findings');\n"
"showFind(F);\n"
"// 3. baud scan\n"
"dstep(2, 'run');\n"
"const s2 = await dc('s=2');\n"
"let found = s2.found, foundAddr = c.addr, foundSw = false;\n"
"const alive = s2.t.filter(function (x) { return x[1] !== 1 && x[1] !== 5; });\n"
"const exc = s2.t.filter(function (x) { return x[1] === 5; });\n"
"if (found === c.baud) {\n"
"pass(F, 'NPK sensor answers at ' + found + ' baud', 'Address ' + c.addr + ' replies with valid data.');\n"
"dstep(2, 'ok', 'Sensor answered at ' + found + ' baud');\n"
"} else if (found) {\n"
"F.push({ s: 'bad', t: 'Wrong baud rate', d: 'The NPK sensor answers at ' + found + ' baud, but the setting is ' + c.baud + '.', fix: { label: 'Set baud to ' + found, qs: 'baud=' + found } });\n"
"dstep(2, 'bad', 'Sensor answered at ' + found + ' baud');\n"
"} else if (exc.length) {\n"
"F.push({ s: 'bad', t: 'NPK sensor answers but refuses the register', d: 'It replied with a Modbus exception. Wiring and baud are fine, but this sensor uses different register numbers for N, P and K. Check the datasheet.' });\n"
"dstep(2, 'warn', 'Sensor is alive but refused register 0x1E');\n"
"} else {\n"
"dstep(2, alive.length ? 'warn' : 'bad', alive.length ? 'Bytes came back but none were valid' : 'No answer at any baud rate');\n"
"}\n"
"showFind(F);\n"
"// 4. RX/TX swap\n"
"if (!found && !exc.length) {\n"
"dstep(3, 'run');\n"
"const s3 = await dc('s=3');\n"
"if (s3.found) {\n"
"F.push({ s: 'bad', t: 'RX and TX wires are swapped', d: 'The NPK sensor answers at ' + s3.found + ' baud when RX and TX change roles. Swap the RO and DI wires, or let the Doctor swap the pins in software.', fix: { label: 'Swap RX/TX and set ' + s3.found + ' baud', qs: 'rx=' + c.tx + '&tx=' + c.rx + '&baud=' + s3.found } });\n"
"found = s3.found; foundSw = true;\n"
"dstep(3, 'bad', 'Swapped: the sensor answered');\n"
"} else dstep(3, 'ok', 'RX and TX are the right way round');\n"
"} else dstep(3, 'skip', 'Skipped: the sensor already answered');\n"
"showFind(F);\n"
"// 5. address scan\n"
"if (!found && !exc.length) {\n"
"dstep(4, 'run');\n"
"const s4 = await dc('s=4&b=' + c.baud);\n"
"const hit = s4.t.filter(function (x) { return x[1] === 0; })[0];\n"
"const hexc = s4.t.filter(function (x) { return x[1] === 5; })[0];\n"
"if (hit) {\n"
"F.push({ s: 'bad', t: 'Wrong slave address', d: 'The NPK sensor answers at address ' + hit[0] + ', but the setting is ' + c.addr + '.', fix: { label: 'Set address to ' + hit[0], qs: 'addr=' + hit[0] } });\n"
"found = c.baud; foundAddr = hit[0];\n"
"dstep(4, 'bad', 'Sensor found at address ' + hit[0]);\n"
"} else if (hexc) {\n"
"F.push({ s: 'bad', t: 'NPK sensor found at address ' + hexc[0] + ' but refuses the register', d: 'Set the address to ' + hexc[0] + ' and check the datasheet for the N, P and K register numbers.', fix: { label: 'Set address to ' + hexc[0], qs: 'addr=' + hexc[0] } });\n"
"dstep(4, 'warn', 'Alive at address ' + hexc[0]);\n"
"} else dstep(4, 'ok', 'No answer from addresses 1 to 32');\n"
"} else dstep(4, 'skip', 'Skipped: the sensor already answered');\n"
"showFind(F);\n"
"// 6. read test\n"
"if (found) {\n"
"dstep(5, 'run');\n"
"const s5 = await dc('s=5&b=' + found + '&a=' + foundAddr + (foundSw ? '&sw=1' : ''));\n"
"const okN = [0, 0, 0], last = [0, 0, 0], all = [];\n"
"s5.r.forEach(function (x, i) { if (x[0] === 0) { okN[i % 3]++; last[i % 3] = x[1]; all.push(x[1]); } });\n"
"const tot = okN[0] + okN[1] + okN[2];\n"
"if (tot === 9) {\n"
"pass(F, 'NPK readings are stable', 'N ' + last[0] + ', P ' + last[1] + ', K ' + last[2] + ' mg/kg. All 9 reads succeeded.');\n"
"dstep(5, 'ok', 'N ' + last[0] + ', P ' + last[1] + ', K ' + last[2] + ' mg/kg');\n"
"} else if (tot === 0) {\n"
"F.push({ s: 'bad', t: 'NPK reads fail now', d: 'The sensor answered during the scan but every read failed. Check the power and the wires, then run the Doctor again.' });\n"
"dstep(5, 'bad', 'All reads failed');\n"
"} else {\n"
"F.push({ s: 'warn', t: (9 - tot) + ' of 9 NPK reads failed', d: 'The link is unreliable. Check the sensor power (weak supply), loose wires, long cables, or add a 120 ohm resistor across A and B.' });\n"
"dstep(5, 'warn', tot + ' of 9 reads worked');\n"
"}\n"
"for (let i = 0; i < 3; i++) if (tot > 0 && okN[i] === 0) F.push({ s: 'warn', t: NAMES[i] + ' never answers', d: 'The other registers work. Some sensors only report two of the three values.' });\n"
"if (all.length && all.every(function (v) { return v === 0; })) F.push({ s: 'warn', t: 'All NPK values are 0', d: 'Normal if the probe is in air. Push it into moist soil and read again.' });\n"
"if (all.some(function (v) { return v > 1999; })) F.push({ s: 'warn', t: 'A value is above 1999 mg/kg', d: 'That is above the range of most NPK sensors. Check the register map and the sensor datasheet.' });\n"
"} else {\n"
"dstep(5, 'skip', 'Skipped: no NPK sensor found');\n"
"F.push({ s: 'bad', t: 'No NPK sensor detected', d: 'The Doctor tried ' + s2.t.length + ' baud rates, swapped RX/TX, and addresses 1 to 32. ' + (alive.length ? 'Some bytes came back but none were valid replies, which usually means A and B are swapped.' : 'No bytes came back at all.') });\n"
"F.push({ s: 'bad', t: 'Most likely: A and B swapped', d: 'Swap the two RS485 wires at the module (A to B, B to A) and run the Doctor again. Code cannot test this one.' });\n"
"F.push({ s: 'warn', t: 'Check the NPK sensor power', d: 'V+ goes to the 5V pin (5-24 V sensor) and the sensor GND must be joined to the ESP32 GND.' });\n"
"F.push({ s: 'warn', t: 'Check the module power and DE/RE', d: 'Module VCC goes to 3V3. If it has DE and RE pins, tie them together and connect them to GPIO ' + c.de + '. A module with only RXD and TXD needs no DE/RE wire.' });\n"
"F.push({ s: 'warn', t: 'Check RO and DI', d: 'RO goes to GPIO ' + c.rx + ' and DI goes to GPIO ' + c.tx + '.' });\n"
"}\n"
"showFind(F);\n"
"// 7. moisture sensor\n"
"dstep(6, 'run');\n"
"const s7 = await dc('s=7');\n"
"const floatDiff = s7.hi - s7.lo;\n"
"const spread = s7.max - s7.min;\n"
"if (floatDiff > 1500) {\n"
"F.push({ s: 'bad', t: 'No moisture sensor detected', d: 'GPIO ' + c.mo + ' is floating: its level just follows the internal pull-up and pull-down resistors, so nothing is driving it. Connect the sensor AOUT wire to GPIO ' + c.mo + ', and check the VCC (3V3) and GND wires.' });\n"
"dstep(6, 'bad', 'No sensor detected on GPIO ' + c.mo);\n"
"} else if (s7.avg < 150) {\n"
"F.push({ s: 'bad', t: 'Moisture signal stuck at 0', d: 'A sensor seems to be there, but the signal is 0 V. Usually the sensor has no power: check the VCC wire goes to 3V3 and GND is joined. AOUT may also touch GND.' });\n"
"dstep(6, 'bad', 'Signal stuck at 0 V');\n"
"} else if (s7.avg > 4050) {\n"
"F.push({ s: 'bad', t: 'Moisture signal stuck high', d: 'The signal is at the top of the range. AOUT may touch 3V3, or the wire is on the wrong GPIO. Use GPIO 1 to 10.' });\n"
"dstep(6, 'bad', 'Signal stuck high');\n"
"} else if (spread > 300) {\n"
"F.push({ s: 'warn', t: 'Moisture signal is unstable', d: 'The reading jumps by ' + spread + ' counts. Check for a loose AOUT wire, a weak 3V3 supply, or long wires near the Wi-Fi antenna.' });\n"
"dstep(6, 'warn', 'Sensor found but unstable');\n"
"} else {\n"
"const lo = Math.min(c.dry, c.wet), hi = Math.max(c.dry, c.wet);\n"
"let pct = (s7.avg - c.dry) / (c.wet - c.dry) * 100;\n"
"pct = Math.max(0, Math.min(100, pct));\n"
"pass(F, 'Moisture sensor detected', 'Steady signal on GPIO ' + c.mo + ': raw ' + s7.avg + ' (about ' + pct.toFixed(0) + ' % moisture).');\n"
"dstep(6, 'ok', 'Raw ' + s7.avg + ', about ' + pct.toFixed(0) + ' %');\n"
"if (s7.avg < lo - 300 || s7.avg > hi + 300) F.push({ s: 'warn', t: 'Moisture calibration looks off', d: 'The reading ' + s7.avg + ' is outside the saved DRY ' + c.dry + ' / WET ' + c.wet + ' range. Calibrate again in Settings > Setup.' });\n"
"if (s7.avg > 3500 && Math.abs(c.dry - c.wet) < 400) F.push({ s: 'warn', t: 'Moisture range is narrow', d: 'DRY and WET are close together. Calibrate again with the probe fully in air, then in water.' });\n"
"}\n"
"} catch (e) {\n"
"F.push({ s: 'bad', t: 'Lost contact with the ESP32', d: 'Check the Wi-Fi connection and run the Doctor again.' });\n"
"}\n"
"try { await dc('s=6'); } catch (e) { }\n"
"showFind(F);\n"
"const nb = F.filter(function (f) { return f.s === 'bad'; }), nw = F.filter(function (f) { return f.s === 'warn'; });\n"
"if (nb.length) setVerdict('bad', nb[0].t, nb.length + ' problem' + (nb.length > 1 ? 's' : '') + ' found. See the findings below.');\n"
"else if (nw.length) setVerdict('warn', 'Works, with warnings', nw.length + ' warning' + (nw.length > 1 ? 's' : '') + '. See the findings below.');\n"
"else setVerdict('ok', 'Everything checks out', 'The NPK sensor and the moisture sensor both work.');\n"
"docBusy = false;\n"
"$('docBtn').disabled = false;\n"
"$('docBtn').textContent = 'Run the Doctor again';\n"
"}\n";

const char PAGE_12[] PROGMEM =
"/* ---------- actions ---------- */\n"
"async function setExp(k) {\n"
"if (!lastD) return;\n"
"const cur = (lastD.exp && lastD.exp[k]) ? 1 : 0;\n"
"try { render(await api('/api/expect?' + k + '=' + (cur ? 0 : 1))); }\n"
"catch (e) { alert('Cannot reach the ESP32.'); }\n"
"}\n"
"function syncTime() {\n"
"return api('/api/time?t=' + Math.floor(Date.now() / 1000) + '&tz=' + (-new Date().getTimezoneOffset() * 60)).catch(function () {});\n"
"}\n"
"async function toggleRec() {\n"
"try {\n"
"if (!recOn) await syncTime();\n"
"render(await api('/api/rec?on=' + (recOn ? 0 : 1) + '&iv=' + iv));\n"
"} catch (e) { alert('Cannot reach the ESP32.'); }\n"
"}\n"
"async function clearLog() {\n"
"if (!confirm('Delete all recorded rows from the ESP32?')) return;\n"
"try { render(await api('/api/clear')); } catch (e) { alert('Cannot reach the ESP32.'); }\n"
"}\n"
"function cfgMsg(ok, t) {\n"
"$('cfgMsg').textContent = t;\n"
"$('cfgMsg').className = 'note' + (ok ? '' : ' warn');\n"
"}\n"
"async function saveCfg() {\n"
"const ids = ['cRx', 'cTx', 'cDe', 'cLed', 'cAddr', 'cMo', 'cDry', 'cWet'];\n"
"for (let i = 0; i < ids.length; i++) if ($(ids[i]).value === '') { cfgMsg(false, 'Fill in every field.'); return; }\n"
"const q = 'rx=' + $('cRx').value + '&tx=' + $('cTx').value + '&de=' + $('cDe').value + '&led=' + $('cLed').value + '&baud=' + $('cBaud').value + '&addr=' + $('cAddr').value +\n"
"'&mo=' + $('cMo').value + '&dry=' + $('cDry').value + '&wet=' + $('cWet').value;\n"
"try {\n"
"const r = await api('/api/config?' + q);\n"
"cfgMsg(!!r.ok, r.msg);\n"
"if (r.ok) { cfgDirty = false; render(await api('/api/all')); }\n"
"} catch (e) { cfgMsg(false, 'Cannot reach the ESP32.'); }\n"
"}\n"
"async function resetCfg() {\n"
"if (!confirm('Go back to the default pins from the sketch?')) return;\n"
"try {\n"
"const r = await api('/api/config?reset=1');\n"
"cfgMsg(!!r.ok, r.msg);\n"
"if (r.ok) { cfgDirty = false; render(await api('/api/all')); }\n"
"} catch (e) { cfgMsg(false, 'Cannot reach the ESP32.'); }\n"
"}\n"
"async function calib(which) {\n"
"try {\n"
"const r = await api('/api/moist?cal=' + which);\n"
"cfgMsg(!!r.ok, r.msg);\n"
"if (r.ok) { cfgDirty = false; render(await api('/api/all')); }\n"
"} catch (e) { cfgMsg(false, 'Cannot reach the ESP32.'); }\n"
"}\n"
"function showSet(t) {\n"
"Array.prototype.forEach.call($('sub').children, function (x) { x.className = (x.getAttribute('data-t') === t) ? 'on' : ''; });\n"
"$('p-dev').hidden = (t !== 'dev');\n"
"$('p-wire').hidden = (t !== 'wire');\n"
"$('p-cfg').hidden = (t !== 'cfg');\n"
"}\n"
"$('devList').addEventListener('click', function (e) {\n"
"const s = e.target.closest('.sw');\n"
"if (s) setExp(s.getAttribute('data-k'));\n"
"});\n"
"$('seg').addEventListener('click', function (e) {\n"
"const b = e.target.closest('button');\n"
"if (b) setIv(+b.getAttribute('data-v'));\n"
"});\n"
"$('recBtn').addEventListener('click', toggleRec);\n"
"$('clrBtn').addEventListener('click', clearLog);\n"
"$('lightSl').addEventListener('input', function () {\n"
"$('lightVal').textContent = this.value + '%';\n"
"api('/api/light?p=' + this.value).catch(function () {});\n"
"});\n"
"$('sub').addEventListener('click', function (e) {\n"
"const b = e.target.closest('button');\n"
"if (b) showSet(b.getAttribute('data-t'));\n"
"});\n"
"$('goSetup').addEventListener('click', function () { showSet('cfg'); });\n"
"$('cfgForm').addEventListener('input', function () { cfgDirty = true; });\n"
"$('cSave').addEventListener('click', saveCfg);\n"
"$('cReset').addEventListener('click', resetCfg);\n"
"$('calDry').addEventListener('click', function () { calib('dry'); });\n"
"$('calWet').addEventListener('click', function () { calib('wet'); });\n"
"$('cSwap').addEventListener('click', function () {\n"
"const a = $('cRx').value;\n"
"$('cRx').value = $('cTx').value;\n"
"$('cTx').value = a;\n"
"cfgDirty = true;\n"
"cfgMsg(true, 'RX and TX swapped in the form. Press Save to apply.');\n"
"});\n"
"$('docBtn').addEventListener('click', runDoctor);\n"
"$('docFind').addEventListener('click', async function (e) {\n"
"const b = e.target.closest('[data-fix]');\n"
"if (!b || docBusy) return;\n"
"const f = docF[+b.getAttribute('data-fix')];\n"
"try {\n"
"const r = await api('/api/config?' + f.fix.qs);\n"
"if (!r.ok) { alert(r.msg); return; }\n"
"cfgDirty = false;\n"
"render(await api('/api/all'));\n"
"runDoctor();\n"
"} catch (er) { alert('Cannot reach the ESP32.'); }\n"
"});\n"
"/* ---------- page switching (#live, #log, #light, #pins, #doctor, #settings) ---------- */\n"
"function route() {\n"
"const v = (location.hash || '#live').slice(1);\n"
"view = ['live', 'log', 'light', 'pins', 'doctor', 'settings'].indexOf(v) >= 0 ? v : 'live';\n"
"document.querySelectorAll('.view').forEach(function (e) { e.hidden = (e.id !== 'v-' + view); });\n"
"document.querySelectorAll('.tabs a').forEach(function (a) { a.className = (a.getAttribute('data-v') === view) ? 'on' : ''; });\n"
"window.scrollTo(0, 0);\n"
"}\n"
"window.addEventListener('hashchange', route);\n"
"async function loop() {\n"
"if (docBusy) { setTimeout(loop, 500); return; }\n"
"try {\n"
"render(await api('/api/all'));\n"
"if (view === 'pins') renderPins(await api('/api/pins'));\n"
"document.body.className = '';\n"
"$('dot').className = 'dot ok';\n"
"$('conn').textContent = 'Live, ' + new Date().toLocaleTimeString();\n"
"} catch (e) {\n"
"document.body.className = 'off';\n"
"$('dot').className = 'dot';\n"
"$('conn').textContent = 'Cannot reach the ESP32. Check the Wi-Fi connection.';\n"
"}\n"
"setTimeout(loop, 1000);\n"
"}\n"
"route();\n"
"markIv(iv);\n"
"syncTime();\n"
"setInterval(syncTime, 600000);\n"
"loop();\n"
"})();\n"
"</script>\n"
"</body>\n"
"</html>\n";

const char* const PAGE_PARTS[] = {
  PAGE_00,
  PAGE_01,
  PAGE_02,
  PAGE_03,
  PAGE_04,
  PAGE_05,
  PAGE_06,
  PAGE_07,
  PAGE_08,
  PAGE_09,
  PAGE_10,
  PAGE_11,
  PAGE_12,
};
const uint8_t PAGE_PART_COUNT = 13;

// --------------------------------------------------
// Routes
// --------------------------------------------------
void sendJson(const String& json) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

void handleRoot() {
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html", "");
  for (uint8_t i = 0; i < PAGE_PART_COUNT; i++) {
    server.sendContent_P(PAGE_PARTS[i]);
  }
  server.sendContent("");   // end of page
}

void handleNotFound() {
  server.send(404, "text/plain", "Not found");
}

// /api/pins -> {"p":[[gpio,state],...]}  state: 0 low, 1 high, 2 switching
void handlePins() {
  String j;
  j.reserve(420);
  j = "{\"p\":[";
  for (uint8_t i = 0; i < sizeof(PIN_LIST); i++) {
    if (i) j += ",";
    j += "[";
    j += String((int)PIN_LIST[i]);
    j += ",";
    j += String(pinSample(PIN_LIST[i]));
    j += "]";
  }
  j += "]}";
  sendJson(j);
}

// One JSON with everything the page shows
void sendAll() {
  String j;
  j.reserve(2000);

  j += "{\"up\":" + String((unsigned long)(millis() / 1000));
  j += ",\"clients\":" + String(WiFi.softAPgetStationNum());
  j += ",\"heap\":" + String((unsigned long)ESP.getFreeHeap());
  j += ",\"chip\":\"" + String(ESP.getChipModel()) + "\"";
  j += ",\"ssid\":\"" + String(AP_SSID) + "\"";
  j += ",\"ip\":\"" + WiFi.softAPIP().toString() + "\"";
  j += ",\"baud\":" + String((unsigned long)cfg.baud);
  j += ",\"addr\":" + String(cfg.addr);

  // The pins in use, so the Wiring, Pins and Setup pages always match the code
  j += ",\"pin\":{\"rx\":" + String(cfg.rx);
  j += ",\"tx\":" + String(cfg.tx);
  j += ",\"de\":" + String(cfg.de);
  j += ",\"led\":" + String(cfg.led);
  j += ",\"mo\":" + String(cfg.mo) + "}";

  // Moisture calibration
  j += ",\"cal\":{\"dry\":" + String(cfg.dry);
  j += ",\"wet\":" + String(cfg.wet) + "}";

  j += ",\"exp\":{\"n\":";
  j += EXPECT_NPK ? "1" : "0";
  j += ",\"m\":";
  j += EXPECT_MOIST ? "1" : "0";
  j += "}";
  j += ",\"lim\":{\"mg\":" + String(NPK_ALERT_MG);
  j += ",\"wmg\":" + String(NPK_WARN_MG) + "}";

  // NPK sensor
  j += ",\"npk\":{\"n\":" + String(npk.v[0]);
  j += ",\"p\":" + String(npk.v[1]);
  j += ",\"k\":" + String(npk.v[2]);
  j += ",\"okn\":";  j += npk.ok[0] ? "true" : "false";
  j += ",\"okp\":";  j += npk.ok[1] ? "true" : "false";
  j += ",\"okk\":";  j += npk.ok[2] ? "true" : "false";
  j += ",\"err\":\"";
  j += npk.err;
  j += "\"}";

  // Moisture sensor
  j += ",\"moist\":{\"raw\":" + String(moist.raw);
  j += ",\"pct\":" + String(moist.pct, 1);
  j += ",\"ok\":";
  j += moist.ok ? "true" : "false";
  j += ",\"err\":\"";
  j += moist.err;
  j += "\"}";

  // Status light
  j += ",\"light\":{\"pw\":" + String(lightPower);
  j += ",\"mode\":" + String(lightMode);
  j += ",\"miss\":" + String(missingCount);
  j += ",\"al\":" + String(alertBits) + "}";

  // Recorder
  j += ",\"rec\":{\"on\":";
  j += recOn ? "1" : "0";
  j += ",\"iv\":" + String(recIntervalS);
  j += ",\"rows\":" + String(recRows);
  j += ",\"size\":" + String((unsigned long)(logFileSize() + rowBuf.length()));
  j += ",\"full\":";
  j += recFull ? "1" : "0";
  j += ",\"fs\":";
  j += fsReady ? "1" : "0";
  j += ",\"prev\":";
  j += (fsReady && LittleFS.exists(LOG_PREV_PATH)) ? "1" : "0";
  j += ",\"synced\":";
  j += timeSynced ? "1" : "0";
  j += "}}";

  sendJson(j);
}

void handleAll() {
  sendAll();
}

// /api/rec?on=1&iv=5
void handleRec() {
  if (server.hasArg("on") && fsReady) {
    if (server.arg("on").toInt() == 1) {
      uint16_t iv = server.hasArg("iv") ? (uint16_t)server.arg("iv").toInt() : recIntervalS;
      startRec(iv);
    } else {
      stopRec();
    }
  }
  sendAll();
}

void handleClear() {
  clearLog();
  sendAll();
}

// /api/expect?n=1&m=1  - is each sensor expected (counts for the status light)
void handleExpect() {
  if (server.hasArg("n")) {
    EXPECT_NPK = server.arg("n").toInt() == 1;
    prefs.putBool("en", EXPECT_NPK);
  }
  if (server.hasArg("m")) {
    EXPECT_MOIST = server.arg("m").toInt() == 1;
    prefs.putBool("em", EXPECT_MOIST);
  }
  sendAll();
}

// /api/light?p=0..100
void handleLight() {
  if (server.hasArg("p")) {
    lightPower = (uint8_t)constrain(server.arg("p").toInt(), 0, 100);
  }
  sendAll();
}

// /api/time?t=<epoch seconds>&tz=<offset seconds>
void handleTime() {
  if (server.hasArg("t")) {
    baseEpoch = (uint32_t)strtoul(server.arg("t").c_str(), NULL, 10);
    baseMs = millis();
    tzSec = server.hasArg("tz") ? (int32_t)server.arg("tz").toInt() : 0;
    timeSynced = baseEpoch > 1600000000UL;
  }
  sendJson("{\"ok\":1}");
}

// /api/moist?cal=dry | cal=wet  - saves the current raw reading as DRY or WET
void handleMoist() {
  String which = server.hasArg("cal") ? server.arg("cal") : "";
  if (which != "dry" && which != "wet") {
    sendJson("{\"ok\":0,\"msg\":\"Unknown calibration step.\"}");
    return;
  }
  uint16_t mn, mx;
  uint16_t avg = adcAvg(cfg.mo, 64, &mn, &mx);
  if (avg < 150 || avg > 4050 || (mx - mn) > 300) {
    sendJson("{\"ok\":0,\"msg\":\"Not saved. No steady signal from the moisture sensor. Run the Doctor.\"}");
    return;
  }
  chk = cfg;
  if (which == "dry") chk.dry = avg; else chk.wet = avg;
  int dd = (int)chk.dry - (int)chk.wet;
  if (dd < 0) dd = -dd;
  String m = (which == "dry" ? "DRY saved: " : "WET saved: ") + String(avg) + ".";
  if (dd < 100) m += " DRY and WET are still too close. Do the other step too.";
  cfg = chk;     // allowed even if close, so you can do the steps in any order
  saveCfg();
  moistPoll();
  sendJson("{\"ok\":1,\"msg\":\"" + m + "\"}");
}

// /api/config?rx=14&tx=13&de=10&led=48&baud=9600&addr=1&mo=4&dry=2800&wet=1200   (any subset)
// /api/config?reset=1  -> back to the #define defaults
void handleConfig() {
  chk = cfg;
  if (server.hasArg("reset")) {
    chk = CFG_DEFAULT;
  } else {
    if (server.hasArg("rx"))   chk.rx   = (uint8_t)constrain(server.arg("rx").toInt(), 0, 255);
    if (server.hasArg("tx"))   chk.tx   = (uint8_t)constrain(server.arg("tx").toInt(), 0, 255);
    if (server.hasArg("de"))   chk.de   = (uint8_t)constrain(server.arg("de").toInt(), 0, 255);
    if (server.hasArg("led"))  chk.led  = (uint8_t)constrain(server.arg("led").toInt(), 0, 255);
    if (server.hasArg("baud")) chk.baud = (uint32_t)server.arg("baud").toInt();
    if (server.hasArg("addr")) chk.addr = (uint8_t)constrain(server.arg("addr").toInt(), 0, 255);
    if (server.hasArg("mo"))   chk.mo   = (uint8_t)constrain(server.arg("mo").toInt(), 0, 255);
    if (server.hasArg("dry"))  chk.dry  = (uint16_t)constrain(server.arg("dry").toInt(), 0, 65535);
    if (server.hasArg("wet"))  chk.wet  = (uint16_t)constrain(server.arg("wet").toInt(), 0, 65535);
  }

  uint8_t worst = checkCfg();
  if (worst >= 2) {
    String m = "Not saved. ";
    for (uint8_t k = 0; k < issN; k++)
      if (issLvl[k] >= 2) { m += issMsg[k]; break; }
    sendJson("{\"ok\":0,\"msg\":\"" + m + "\"}");
    return;
  }

  String m = "Saved and applied.";
  for (uint8_t k = 0; k < issN; k++)
    if (issLvl[k] == 1) { m += " Note: " + issMsg[k]; break; }

  uint8_t oldDe = cfg.de, oldLed = cfg.led, oldMo = cfg.mo;
  cfg = chk;
  saveCfg();
  if (oldLed != cfg.led) neopixelWrite(oldLed, 0, 0, 0);
  if (oldDe != cfg.de) pinMode(oldDe, INPUT);
  if (oldMo != cfg.mo) pinMode(oldMo, INPUT);
  applyUart();
  moistApply();
  for (uint8_t i = 0; i < 3; i++) npk.got[i] = false;
  moist.ok = false;
  moist.fails = 0;
  Serial.printf("Settings saved: RX %d, TX %d, DE/RE %d, LED %d, %lu baud, address %d, moisture GPIO %d (dry %u, wet %u)\n",
                cfg.rx, cfg.tx, cfg.de, cfg.led, (unsigned long)cfg.baud, cfg.addr, cfg.mo,
                (unsigned)cfg.dry, (unsigned)cfg.wet);
  sendJson("{\"ok\":1,\"msg\":\"" + m + "\"}");
}

// --------------------------------------------------
// Doctor: /api/doctor?s=N  (the page calls the steps one after another)
//   0 settings check      1 pin signals        2 NPK baud scan
//   3 RX/TX swap test     4 address scan       5 NPK read test
//   6 finish (restores the normal settings)
//   7 moisture sensor test (floating-pin test + steadiness)
// --------------------------------------------------
const uint32_t BAUD_LIST[] = {9600, 4800, 19200, 2400, 38400, 57600, 115200};
const uint8_t BAUD_N = 7;

// Asks register 0x1E at every common baud rate (the saved one first).
String doctorBaudScan(bool swap, uint8_t attempts) {
  uint32_t order[8];
  uint8_t on = 0;
  order[on++] = cfg.baud;
  for (uint8_t i = 0; i < BAUD_N; i++)
    if (BAUD_LIST[i] != cfg.baud) order[on++] = BAUD_LIST[i];

  String t = "[";
  uint32_t found = 0;
  for (uint8_t k = 0; k < on; k++) {
    uint32_t b = order[k];
    uartStart(b, swap);
    uint8_t best = R_SILENT, nb = 0;
    for (uint8_t a = 0; a < attempts; a++) {
      uint8_t st = modbusRead(cfg.addr, 0x001E, 180, false);
      if (st == R_OK) { best = R_OK; nb = mr.n; break; }
      if (st != R_SILENT) { best = st; nb = mr.n; }
      delay(20);
    }
    if (k) t += ",";
    t += "[" + String((unsigned long)b) + "," + String(best) + "," + String(nb) + "]";
    if (best == R_OK) { found = b; break; }
  }
  t += "]";
  return "\"t\":" + t + ",\"found\":" + String((unsigned long)found);
}

void handleDoctor() {
  int s = server.hasArg("s") ? server.arg("s").toInt() : -1;
  docActive = true;
  docLastMs = millis();
  Serial.printf("Doctor step %d\n", s);
  String j;

  switch (s) {
    case 0: {
      chk = cfg;
      checkCfg();
      j = "{\"s\":0,\"cfg\":{\"rx\":" + String(cfg.rx) + ",\"tx\":" + String(cfg.tx) +
          ",\"de\":" + String(cfg.de) + ",\"baud\":" + String((unsigned long)cfg.baud) +
          ",\"addr\":" + String(cfg.addr) + ",\"mo\":" + String(cfg.mo) +
          ",\"dry\":" + String(cfg.dry) + ",\"wet\":" + String(cfg.wet) + "},\"iss\":[";
      for (uint8_t k = 0; k < issN; k++) {
        if (k) j += ",";
        j += "[" + String(issLvl[k]) + ",\"" + issMsg[k] + "\"]";
      }
      j += "]}";
      break;
    }
    case 1: {
      pinMode(cfg.de, OUTPUT);
      digitalWrite(cfg.de, HIGH);
      delay(3);
      int dh = pinSample(cfg.de);
      digitalWrite(cfg.de, LOW);
      delay(3);
      int dl = pinSample(cfg.de);
      uartStart(cfg.baud, false);
      int rxl = pinSample(cfg.rx);
      int txl = pinSample(cfg.tx);
      j = "{\"s\":1,\"de\":[" + String(dh) + "," + String(dl) + "],\"rx\":" + String(rxl) +
          ",\"tx\":" + String(txl) + "}";
      break;
    }
    case 2:
      j = "{\"s\":2," + doctorBaudScan(false, 2) + "}";
      break;
    case 3:
      j = "{\"s\":3," + doctorBaudScan(true, 2) + "}";
      break;
    case 4: {
      uint32_t b = server.hasArg("b") ? (uint32_t)server.arg("b").toInt() : cfg.baud;
      bool sw = server.hasArg("sw") && server.arg("sw").toInt() == 1;
      uartStart(b, sw);
      String t = "[";
      bool firstItem = true;
      uint8_t found = 0;
      for (uint8_t a = 1; a <= 32; a++) {
        uint8_t st = modbusRead(a, 0x001E, 100, false);
        if (st != R_SILENT) {
          if (!firstItem) t += ",";
          firstItem = false;
          t += "[" + String(a) + "," + String(st) + "]";
        }
        if (st == R_OK) { found = a; break; }
      }
      t += "]";
      j = "{\"s\":4,\"t\":" + t + ",\"found\":" + String(found) + "}";
      break;
    }
    case 5: {
      uint32_t b = server.hasArg("b") ? (uint32_t)server.arg("b").toInt() : cfg.baud;
      uint8_t a = server.hasArg("a") ? (uint8_t)server.arg("a").toInt() : cfg.addr;
      bool sw = server.hasArg("sw") && server.arg("sw").toInt() == 1;
      uartStart(b, sw);
      const uint16_t regs[3] = {0x001E, 0x001F, 0x0020};
      j = "{\"s\":5,\"r\":[";
      for (uint8_t round = 0; round < 3; round++) {
        for (uint8_t i = 0; i < 3; i++) {
          uint8_t st = modbusRead(a, regs[i], 150, false);
          if (round || i) j += ",";
          j += "[" + String(st) + "," + String(st == R_OK ? mr.val : 0) + "]";
          delay(30);
        }
      }
      j += "]}";
      break;
    }
    case 6: {
      applyUart();
      moistApply();
      docActive = false;
      j = "{\"s\":6,\"ok\":1}";
      break;
    }
    case 7: {
      // Floating-pin test: a pin with nothing connected follows the internal
      // pull-down (reads ~0) and pull-up (reads ~4095). A real sensor drives
      // the pin, so both readings stay close together.
      uint8_t p = cfg.mo;
      analogSetPinAttenuation(p, ADC_11db);
      pinMode(p, INPUT_PULLDOWN);
      delay(40);
      uint16_t lo = adcAvg(p, 16, NULL, NULL);
      pinMode(p, INPUT_PULLUP);
      delay(40);
      uint16_t hi = adcAvg(p, 16, NULL, NULL);
      pinMode(p, INPUT);
      delay(40);
      uint16_t mn, mx;
      uint16_t avg = adcAvg(p, 64, &mn, &mx);
      j = "{\"s\":7,\"lo\":" + String(lo) + ",\"hi\":" + String(hi) +
          ",\"avg\":" + String(avg) + ",\"min\":" + String(mn) + ",\"max\":" + String(mx) + "}";
      break;
    }
    default:
      j = "{\"s\":-1}";
      break;
  }

  docLastMs = millis();
  sendJson(j);
}

void streamLog(const char* path, const char* name) {
  File f = LittleFS.open(path, FILE_READ);
  if (!f) {
    server.send(500, "text/plain", "Could not open log file");
    return;
  }
  server.sendHeader("Content-Disposition", String("attachment; filename=") + name);
  server.sendHeader("Cache-Control", "no-store");
  server.streamFile(f, "text/csv");
  f.close();
}

// /log.csv -> download the recorded file
void handleDownload() {
  if (!fsReady) {
    server.send(500, "text/plain", "Flash storage not available");
    return;
  }
  flushLog();
  ensureHeader();
  streamLog(LOG_PATH, "npk_log.csv");
}

// /log_prev.csv -> old log kept when the CSV columns changed
void handleDownloadPrev() {
  if (!fsReady || !LittleFS.exists(LOG_PREV_PATH)) {
    server.send(404, "text/plain", "No archived log available.");
    return;
  }
  streamLog(LOG_PREV_PATH, "npk_log_previous.csv");
}

// --------------------------------------------------
// Setup / loop
// --------------------------------------------------
void setup() {
  Serial.begin(115200);

  prefs.begin("npk", false);
  EXPECT_NPK = prefs.getBool("en", EXPECT_NPK);
  EXPECT_MOIST = prefs.getBool("em", EXPECT_MOIST);

  // pins and serial settings: saved ones, or the #define defaults
  if (FORCE_DEFAULTS) {
    cfg = CFG_DEFAULT;
    saveCfg();
  } else {
    loadCfg();
  }
  chk = cfg;
  if (checkCfg() >= 2) {          // saved settings are broken: use the defaults
    cfg = CFG_DEFAULT;
    saveCfg();
  }

  // Status light self-test on the onboard RGB LED:
  // red, orange, yellow, green, blue, purple, off
  ledOut(255, 0, 0);   delay(200);
  ledOut(255, 85, 0);  delay(200);
  ledOut(255, 190, 0); delay(200);
  ledOut(0, 255, 0);   delay(200);
  ledOut(0, 120, 255); delay(200);
  ledOut(200, 0, 255); delay(200);
  ledOut(0, 0, 0);

  Serial.println();
  Serial.println("================================");
  Serial.println(" ESP32-S3 NPK + MOISTURE MONITOR");
  Serial.println("================================");

  applyUart();
  moistApply();
  Serial.printf("RS485: RX GPIO %d, TX GPIO %d, DE/RE GPIO %d, %lu baud, address %d\n",
                cfg.rx, cfg.tx, cfg.de, (unsigned long)cfg.baud, cfg.addr);
  Serial.printf("Moisture: AOUT GPIO %d, dry %u, wet %u\n", cfg.mo, (unsigned)cfg.dry, (unsigned)cfg.wet);

  fsReady = LittleFS.begin(true);   // true = format on first use
  Serial.println(fsReady ? "Flash storage ready (CSV log)."
                         : "ERROR: LittleFS could not start. CSV disabled.");
  archiveOldLogIfHeaderChanged();
  recRows = countRows();

  WiFi.mode(WIFI_AP);
  if (WiFi.softAP(AP_SSID, AP_PASSWORD)) {
    Serial.print("Wi-Fi: ");
    Serial.print(AP_SSID);
    Serial.print(" / ");
    Serial.println(AP_PASSWORD);
    Serial.print("Dashboard: http://");
    Serial.println(WiFi.softAPIP());
  } else {
    Serial.println("ERROR: Wi-Fi AP could not start.");
  }

  server.on("/", handleRoot);
  server.on("/api/all", handleAll);
  server.on("/api/pins", handlePins);
  server.on("/api/rec", handleRec);
  server.on("/api/clear", handleClear);
  server.on("/api/light", handleLight);
  server.on("/api/expect", handleExpect);
  server.on("/api/time", handleTime);
  server.on("/api/config", handleConfig);
  server.on("/api/moist", handleMoist);
  server.on("/api/doctor", handleDoctor);
  server.on("/log.csv", handleDownload);
  server.on("/log_prev.csv", handleDownloadPrev);
  server.onNotFound(handleNotFound);
  server.begin();
  Serial.println("Web server started.");
}

uint32_t lastNpkMs = 0;

void loop() {
  server.handleClient();
  lightsUpdate();
  uint32_t now = millis();

  // safety: if the Doctor page vanished mid-test, give the lines back
  if (docActive && now - docLastMs > 25000) {
    applyUart();
    moistApply();
    docActive = false;
  }

  // read the moisture sensor every second
  if (!docActive && now - lastMoistMs >= 1000) {
    lastMoistMs = now;
    moistPoll();
  }

  // read N, P, K every 2 seconds
  if (!docActive && now - lastNpkMs >= 2000) {
    lastNpkMs = now;
    npkPoll();
    npkUpdateFlags();
  }

  // CSV recorder
  if (recOn && (now - lastLogMs >= (uint32_t)recIntervalS * 1000UL)) {
    lastLogMs = now;
    logRow();
  }

  delay(1);
}