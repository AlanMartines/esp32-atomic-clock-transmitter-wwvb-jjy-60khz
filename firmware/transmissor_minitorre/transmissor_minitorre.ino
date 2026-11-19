#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <HardwareSerial.h>
#include <Preferences.h>
#include <time.h>
#include <sys/time.h>
#include "driver/ledc.h"

// ================= CONFIGURAÇÕES DE REDE =================
const char* DEFAULT_WIFI_SSID = "";
const char* DEFAULT_WIFI_PASS = "";

String savedSsid = "";
String savedPass = "";

const char* AP_SSID   = "Minitorre-JJY";
const char* AP_PASS   = "1357902468";
const char* MDNS_HOST = "minitorre"; // Acesso via http://minitorre.local

const char* NTP_SERVER_1 = "a.st1.ntp.br";
const char* NTP_SERVER_2 = "pool.ntp.org";

// ================= PINOS DE HARDWARE =====================
static const int STATUS_LED_PIN = 2;  // LED azul onboard do ESP32 DevKit V1

// GPS NEO-6M na UART2 (já validados)
static const int GPS_RX_PIN     = 16; // Ligar no TX do GPS
static const int GPS_TX_PIN     = 17; // Ligar no RX do GPS

// Ponte H L9110S (saída diferencial de 60 kHz)
static const int HBRIDGE_IA_PIN = 18; // Ligar no A-IA da L9110S
static const int HBRIDGE_IB_PIN = 19; // Ligar no A-IB da L9110S

// ================= CONFIGURAÇÕES DO GPS (NATIVO) =========
HardwareSerial gpsSerial(2);
char nmeaBuffer[100];
char lastRawNmea[100] = "Aguardando dados do GPS...";
uint8_t nmeaIdx = 0;

int gpsSatellites = 0;
bool gpsFixValid = false;
float gpsHdop = 99.9;
char gpsLat[16] = "--";
char gpsLon[16] = "--";
unsigned long gpsBytesRead = 0;
unsigned long gpsValidSentences = 0;
unsigned long gpsBadChecksums = 0;

// ================= SERVIDOR WEB E MEMÓRIA NVS ============
WebServer server(80);
Preferences prefs;

int tzOffsetMinutes = -240; // Padrão: UTC-4 (Campo Grande / MAO)
bool wifiScanRunning = false;
bool bootCountCleared = false;

// ================= CONTROLE DA PORTADORA 60 kHz ==========
enum RfMode {
  RF_OFF  = 0,
  RF_WWVB = 1, // UTC puro (Citizen H800 em MAO)
  RF_JJY  = 2, // JST (UTC+9)
  RF_CAL  = 3  // Onda contínua 100% para sintonia do ferrite
};

enum TxPolicy {
  TX_CONTINUOUS = 0, // Transmite 24h por dia enquanto o modo RF != OFF
  TX_SMART      = 1  // Burst 10 min ao ligar / manual + janelas 02:00, 03:00 e 04:00 locais
};

RfMode rfMode = RF_WWVB;
TxPolicy txPolicy = TX_SMART;

unsigned long burstEndMillis = 0;
bool startupBurstTriggered = false;
int lastAutoScheduleKey = -1;

uint8_t currentFrame[60];
int lastEncodedMinute = -1;
int currentSecond = 0;
char currentBitLabel[28] = "OFF";
char txStateLabel[36] = "Aguardando...";
bool carrierActiveNow = false;

// ================= CONTROLE DA CASCATA ===================
enum TimeSource {
  SRC_NONE         = 0,
  SRC_ESP_HOLDOVER = 1,
  SRC_WIFI_LOCAL   = 2,
  SRC_NTP          = 3,
  SRC_GPS          = 4
};

TimeSource currentSource = SRC_NONE;
unsigned long lastGpsSyncMillis  = 0;
unsigned long lastNtpSyncMillis  = 0;
unsigned long lastWifiSyncMillis = 0;
unsigned long lastAnySyncMillis  = 0;

const unsigned long GPS_TTL_MS   = 15000UL;
const unsigned long NTP_TTL_MS   = 3600000UL;
const unsigned long BURST_DUR_MS = 600000UL; // 10 minutos

// ================= PWM DIFERENCIAL 60 kHz (LEDC) =========
void setupCarrier60kHz() {
  ledc_timer_config_t timer_conf = {};
  timer_conf.speed_mode      = LEDC_HIGH_SPEED_MODE;
  timer_conf.duty_resolution = LEDC_TIMER_8_BIT; // 0..255 (50% = 128)
  timer_conf.timer_num       = LEDC_TIMER_0;
  timer_conf.freq_hz         = 60000;            // 60.000 Hz exatos
  timer_conf.clk_cfg         = LEDC_AUTO_CLK;
  ledc_timer_config(&timer_conf);

  // Canal 0 -> A-IA (Fase 0°)
  ledc_channel_config_t ch_a = {};
  ch_a.gpio_num   = HBRIDGE_IA_PIN;
  ch_a.speed_mode = LEDC_HIGH_SPEED_MODE;
  ch_a.channel    = LEDC_CHANNEL_0;
  ch_a.intr_type  = LEDC_INTR_DISABLE;
  ch_a.timer_sel  = LEDC_TIMER_0;
  ch_a.duty       = 0;
  ch_a.hpoint     = 0;
  ledc_channel_config(&ch_a);

  // Canal 1 -> A-IB (Contra-fase 180° via hpoint = 128)
  ledc_channel_config_t ch_b = {};
  ch_b.gpio_num   = HBRIDGE_IB_PIN;
  ch_b.speed_mode = LEDC_HIGH_SPEED_MODE;
  ch_b.channel    = LEDC_CHANNEL_1;
  ch_b.intr_type  = LEDC_INTR_DISABLE;
  ch_b.timer_sel  = LEDC_TIMER_0;
  ch_b.duty       = 0;
  ch_b.hpoint     = 128;
  ledc_channel_config(&ch_b);
}

inline void setCarrierOutput(bool on) {
  if (on == carrierActiveNow) return;
  carrierActiveNow = on;
  uint32_t duty = on ? 128 : 0;
  ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_0, duty);
  ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_0);
  ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1, duty);
  ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1);

  // Espelha a portadora no LED azul da placa (GPIO 2)
  digitalWrite(STATUS_LED_PIN, on ? HIGH : LOW);
}

// ================= CODIFICAÇÃO DE QUADRO WWVB (UTC) ======
bool isLeapYear(int year) {
  return ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0));
}

void buildWwvbFrame(const struct tm* utc) {
  memset(currentFrame, 0, sizeof(currentFrame));

  currentFrame[0]  = 2; // P0
  currentFrame[9]  = 2; // P1
  currentFrame[19] = 2; // P2
  currentFrame[29] = 2; // P3
  currentFrame[39] = 2; // P4
  currentFrame[49] = 2; // P5
  currentFrame[59] = 2; // P0

  int min  = utc->tm_min;
  int hour = utc->tm_hour;
  int doy  = utc->tm_yday + 1;
  int year = (utc->tm_year + 1900) % 100;

  int m10 = min / 10, m1 = min % 10;
  currentFrame[1] = (m10 & 4) ? 1 : 0;
  currentFrame[2] = (m10 & 2) ? 1 : 0;
  currentFrame[3] = (m10 & 1) ? 1 : 0;
  currentFrame[5] = (m1  & 8) ? 1 : 0;
  currentFrame[6] = (m1  & 4) ? 1 : 0;
  currentFrame[7] = (m1  & 2) ? 1 : 0;
  currentFrame[8] = (m1  & 1) ? 1 : 0;

  int h10 = hour / 10, h1 = hour % 10;
  currentFrame[12] = (h10 & 2) ? 1 : 0;
  currentFrame[13] = (h10 & 1) ? 1 : 0;
  currentFrame[15] = (h1  & 8) ? 1 : 0;
  currentFrame[16] = (h1  & 4) ? 1 : 0;
  currentFrame[17] = (h1  & 2) ? 1 : 0;
  currentFrame[18] = (h1  & 1) ? 1 : 0;

  int d100 = doy / 100, d10 = (doy / 10) % 10, d1 = doy % 10;
  currentFrame[22] = (d100 & 2) ? 1 : 0;
  currentFrame[23] = (d100 & 1) ? 1 : 0;
  currentFrame[25] = (d10  & 8) ? 1 : 0;
  currentFrame[26] = (d10  & 4) ? 1 : 0;
  currentFrame[27] = (d10  & 2) ? 1 : 0;
  currentFrame[28] = (d10  & 1) ? 1 : 0;
  currentFrame[30] = (d1   & 8) ? 1 : 0;
  currentFrame[31] = (d1   & 4) ? 1 : 0;
  currentFrame[32] = (d1   & 2) ? 1 : 0;
  currentFrame[33] = (d1   & 1) ? 1 : 0;

  currentFrame[36] = 1; // DUT1 +0.0s

  int y10 = year / 10, y1 = year % 10;
  currentFrame[45] = (y10 & 8) ? 1 : 0;
  currentFrame[46] = (y10 & 4) ? 1 : 0;
  currentFrame[47] = (y10 & 2) ? 1 : 0;
  currentFrame[48] = (y10 & 1) ? 1 : 0;
  currentFrame[50] = (y1  & 8) ? 1 : 0;
  currentFrame[51] = (y1  & 4) ? 1 : 0;
  currentFrame[52] = (y1  & 2) ? 1 : 0;
  currentFrame[53] = (y1  & 1) ? 1 : 0;

  currentFrame[55] = isLeapYear(utc->tm_year + 1900) ? 1 : 0;
}

// ================= CODIFICAÇÃO DE QUADRO JJY (UTC+9) =====
void buildJjyFrame(time_t nowUtc) {
  memset(currentFrame, 0, sizeof(currentFrame));
  time_t jstEpoch = nowUtc + (9 * 3600);
  struct tm jst;
  gmtime_r(&jstEpoch, &jst);

  currentFrame[0]  = 2;
  currentFrame[9]  = 2;
  currentFrame[19] = 2;
  currentFrame[29] = 2;
  currentFrame[39] = 2;
  currentFrame[49] = 2;
  currentFrame[59] = 2;

  int min  = jst.tm_min;
  int hour = jst.tm_hour;
  int doy  = jst.tm_yday + 1;
  int year = (jst.tm_year + 1900) % 100;
  int wday = jst.tm_wday;

  int m10 = min / 10, m1 = min % 10;
  currentFrame[1] = (m10 & 4) ? 1 : 0;
  currentFrame[2] = (m10 & 2) ? 1 : 0;
  currentFrame[3] = (m10 & 1) ? 1 : 0;
  currentFrame[5] = (m1  & 8) ? 1 : 0;
  currentFrame[6] = (m1  & 4) ? 1 : 0;
  currentFrame[7] = (m1  & 2) ? 1 : 0;
  currentFrame[8] = (m1  & 1) ? 1 : 0;

  int h10 = hour / 10, h1 = hour % 10;
  currentFrame[12] = (h10 & 2) ? 1 : 0;
  currentFrame[13] = (h10 & 1) ? 1 : 0;
  currentFrame[15] = (h1  & 8) ? 1 : 0;
  currentFrame[16] = (h1  & 4) ? 1 : 0;
  currentFrame[17] = (h1  & 2) ? 1 : 0;
  currentFrame[18] = (h1  & 1) ? 1 : 0;

  int d100 = doy / 100, d10 = (doy / 10) % 10, d1 = doy % 10;
  currentFrame[22] = (d100 & 2) ? 1 : 0;
  currentFrame[23] = (d100 & 1) ? 1 : 0;
  currentFrame[25] = (d10  & 8) ? 1 : 0;
  currentFrame[26] = (d10  & 4) ? 1 : 0;
  currentFrame[27] = (d10  & 2) ? 1 : 0;
  currentFrame[28] = (d10  & 1) ? 1 : 0;
  currentFrame[30] = (d1   & 8) ? 1 : 0;
  currentFrame[31] = (d1   & 4) ? 1 : 0;
  currentFrame[32] = (d1   & 2) ? 1 : 0;
  currentFrame[33] = (d1   & 1) ? 1 : 0;

  uint8_t pa1 = currentFrame[12] ^ currentFrame[13] ^ currentFrame[15] ^
                currentFrame[16] ^ currentFrame[17] ^ currentFrame[18];
  uint8_t pa2 = currentFrame[1] ^ currentFrame[2] ^ currentFrame[3] ^
                currentFrame[5] ^ currentFrame[6] ^ currentFrame[7] ^ currentFrame[8];
  currentFrame[36] = pa1;
  currentFrame[37] = pa2;

  int y10 = year / 10, y1 = year % 10;
  currentFrame[41] = (y10 & 8) ? 1 : 0;
  currentFrame[42] = (y10 & 4) ? 1 : 0;
  currentFrame[43] = (y10 & 2) ? 1 : 0;
  currentFrame[44] = (y10 & 1) ? 1 : 0;
  currentFrame[45] = (y1  & 8) ? 1 : 0;
  currentFrame[46] = (y1  & 4) ? 1 : 0;
  currentFrame[47] = (y1  & 2) ? 1 : 0;
  currentFrame[48] = (y1  & 1) ? 1 : 0;

  currentFrame[50] = (wday & 4) ? 1 : 0;
  currentFrame[51] = (wday & 2) ? 1 : 0;
  currentFrame[52] = (wday & 1) ? 1 : 0;
}

// ================= MODULADOR EM TEMPO REAL (60 kHz) ======
void triggerBurst10Min() {
  burstEndMillis = millis() + BURST_DUR_MS;
}

void updateRfModulation() {
  unsigned long nowMs = millis();

  if (rfMode == RF_OFF) {
    setCarrierOutput(false);
    strcpy(currentBitLabel, "DESLIGADO");
    strcpy(txStateLabel, "Standby (RF Desligado)");
    return;
  }

  if (rfMode == RF_CAL) {
    setCarrierOutput(true);
    strcpy(currentBitLabel, "CW 100% (SINTONIA)");
    strcpy(txStateLabel, "Calibração Contínua Ativa");
    return;
  }

  struct timeval tv;
  gettimeofday(&tv, nullptr);

  if (tv.tv_sec < 1700000000) {
    setCarrierOutput(false);
    strcpy(currentBitLabel, "AGUARD. HORA");
    strcpy(txStateLabel, "Bloqueado até sincronizar hora");
    return;
  }

  // Dispara burst automático de 10 min na primeira vez que obtiver hora válida após ligar
  if (!startupBurstTriggered) {
    startupBurstTriggered = true;
    triggerBurst10Min();
  }

  // Verifica janelas automáticas da madrugada no horário local (02:00, 03:00 e 04:00)
  time_t localEpoch = tv.tv_sec + (tzOffsetMinutes * 60);
  struct tm localTm;
  gmtime_r(&localEpoch, &localTm);

  if (txPolicy == TX_SMART && localTm.tm_min == 0 &&
      (localTm.tm_hour == 2 || localTm.tm_hour == 3 || localTm.tm_hour == 4)) {
    int schedKey = localTm.tm_yday * 24 + localTm.tm_hour;
    if (schedKey != lastAutoScheduleKey) {
      lastAutoScheduleKey = schedKey;
      triggerBurst10Min();
    }
  }

  // Decide se a janela de transmissão está aberta agora
  bool allowTx = (txPolicy == TX_CONTINUOUS);
  if (txPolicy == TX_SMART) {
    if (burstEndMillis > nowMs) {
      allowTx = true;
      unsigned long remSec = (burstEndMillis - nowMs) / 1000;
      snprintf(txStateLabel, sizeof(txStateLabel), "Burst Ativo (%lum %02lus rest.)", remSec / 60, remSec % 60);
    } else {
      allowTx = false;
      strcpy(txStateLabel, "Aguardando janela (02h/03h/04h)");
    }
  } else {
    strcpy(txStateLabel, "Transmissão Contínua (24h)");
  }

  if (!allowTx) {
    setCarrierOutput(false);
    strcpy(currentBitLabel, "PAUSADO (JANELA)");
    return;
  }

  struct tm utc;
  gmtime_r(&tv.tv_sec, &utc);
  currentSecond = utc.tm_sec;

  int frameKey = (utc.tm_hour * 60 + utc.tm_min) * 10 + (int)rfMode;
  if (frameKey != lastEncodedMinute) {
    lastEncodedMinute = frameKey;
    if (rfMode == RF_WWVB) buildWwvbFrame(&utc);
    else if (rfMode == RF_JJY) buildJjyFrame(tv.tv_sec);
  }

  uint8_t symbol = currentFrame[currentSecond];
  int ms = tv.tv_usec / 1000;

  if (rfMode == RF_WWVB) {
    int offDurationMs = (symbol == 0) ? 200 : ((symbol == 1) ? 500 : 800);
    setCarrierOutput(ms >= offDurationMs);
    snprintf(currentBitLabel, sizeof(currentBitLabel), "S%02d: %s",
             currentSecond, (symbol == 2) ? "MARCADOR (P)" : (symbol == 1 ? "BIT 1" : "BIT 0"));
  } else {
    int onDurationMs = (symbol == 0) ? 800 : ((symbol == 1) ? 500 : 200);
    setCarrierOutput(ms < onDurationMs);
    snprintf(currentBitLabel, sizeof(currentBitLabel), "S%02d: %s",
             currentSecond, (symbol == 2) ? "MARCADOR (M)" : (symbol == 1 ? "BIT 1" : "BIT 0"));
  }
}

// ================= UTILITÁRIOS DE TEMPO ==================
time_t timegm_utc(struct tm* tm) {
  char* tz = getenv("TZ");
  setenv("TZ", "UTC0", 1);
  tzset();
  time_t ret = mktime(tm);
  if (tz) setenv("TZ", tz, 1);
  else unsetenv("TZ");
  tzset();
  return ret;
}

void setSystemTimeUTC(time_t epochUtc, TimeSource source) {
  struct timeval tv;
  tv.tv_sec = epochUtc;
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
  currentSource = source;
  lastAnySyncMillis = millis();
}

const char* getSourceName(TimeSource src) {
  switch (src) {
    case SRC_GPS:          return "1 - SATÉLITE (GPS NEO-6M)";
    case SRC_NTP:          return "2 - NTP (INTERNET)";
    case SRC_WIFI_LOCAL:   return "3 - WI-FI LOCAL (NAVEGADOR)";
    case SRC_ESP_HOLDOVER: return "4 - ESP32 INTERNO (HOLDOVER)";
    default:               return "0 - AGUARDANDO SINCRONISMO";
  }
}

const char* getRfModeName(RfMode m) {
  switch (m) {
    case RF_WWVB: return "WWVB 60 kHz (UTC - Citizen MAO)";
    case RF_JJY:  return "JJY 60 kHz (JST UTC+9)";
    case RF_CAL:  return "CALIBRAÇÃO (Onda Contínua 100%)";
    default:      return "DESLIGADO (Standby)";
  }
}

String formatUtcOffset(int offsetMin) {
  char sign = (offsetMin >= 0) ? '+' : '-';
  int absMin = abs(offsetMin);
  char buf[16];
  snprintf(buf, sizeof(buf), "UTC%c%02d:%02d", sign, absMin / 60, absMin % 60);
  return String(buf);
}

// ================= PARSER NMEA LEVE E NATIVO =============
bool verifyNmeaChecksum(const char* sentence) {
  if (sentence[0] != '$') return false;
  const char* asterisk = strchr(sentence, '*');
  if (!asterisk || strlen(asterisk) < 3) return false;

  uint8_t calcChecksum = 0;
  for (const char* p = sentence + 1; p < asterisk; p++) {
    calcChecksum ^= (uint8_t)(*p);
  }
  uint8_t sentChecksum = (uint8_t)strtol(asterisk + 1, nullptr, 16);
  return calcChecksum == sentChecksum;
}

bool getNmeaField(const char* sentence, int fieldIndex, char* outBuf, size_t maxLen) {
  int currentField = 0;
  const char* start = sentence;
  for (const char* p = sentence; ; p++) {
    if (*p == ',' || *p == '*' || *p == '\0') {
      if (currentField == fieldIndex) {
        size_t len = p - start;
        if (len >= maxLen) len = maxLen - 1;
        memcpy(outBuf, start, len);
        outBuf[len] = '\0';
        return true;
      }
      if (*p == '*' || *p == '\0') break;
      currentField++;
      start = p + 1;
    }
  }
  outBuf[0] = '\0';
  return false;
}

void parseNmeaSentence(const char* line, unsigned long nowMs) {
  strncpy(lastRawNmea, line, sizeof(lastRawNmea) - 1);
  lastRawNmea[sizeof(lastRawNmea) - 1] = '\0';

  if (!verifyNmeaChecksum(line)) {
    gpsBadChecksums++;
    return;
  }
  gpsValidSentences++;

  if (strncmp(line + 3, "GGA,", 4) == 0) {
    char satStr[8], hdopStr[10];
    if (getNmeaField(line, 7, satStr, sizeof(satStr)) && satStr[0] != '\0') {
      gpsSatellites = atoi(satStr);
    }
    if (getNmeaField(line, 8, hdopStr, sizeof(hdopStr)) && hdopStr[0] != '\0') {
      gpsHdop = atof(hdopStr);
    }
    return;
  }

  if (strncmp(line + 3, "RMC,", 4) == 0) {
    char timeStr[16], statusStr[4], dateStr[10], latVal[14], ns[3], lonVal[14], ew[3];
    getNmeaField(line, 1, timeStr, sizeof(timeStr));
    getNmeaField(line, 2, statusStr, sizeof(statusStr));
    getNmeaField(line, 9, dateStr, sizeof(dateStr));

    gpsFixValid = (statusStr[0] == 'A');

    if (gpsFixValid) {
      getNmeaField(line, 3, latVal, sizeof(latVal));
      getNmeaField(line, 4, ns, sizeof(ns));
      getNmeaField(line, 5, lonVal, sizeof(lonVal));
      getNmeaField(line, 6, ew, sizeof(ew));
      if (latVal[0] != '\0') snprintf(gpsLat, sizeof(gpsLat), "%s %s", latVal, ns);
      if (lonVal[0] != '\0') snprintf(gpsLon, sizeof(gpsLon), "%s %s", lonVal, ew);

      if (strlen(timeStr) >= 6 && strlen(dateStr) == 6 && (nowMs - lastGpsSyncMillis >= 1000)) {
        int hour  = (timeStr[0] - '0') * 10 + (timeStr[1] - '0');
        int min   = (timeStr[2] - '0') * 10 + (timeStr[3] - '0');
        int sec   = (timeStr[4] - '0') * 10 + (timeStr[5] - '0');
        int day   = (dateStr[0] - '0') * 10 + (dateStr[1] - '0');
        int month = (dateStr[2] - '0') * 10 + (dateStr[3] - '0');
        int year  = 2000 + (dateStr[4] - '0') * 10 + (dateStr[5] - '0');

        if (year >= 2025 && month >= 1 && month <= 12 && day >= 1 && day <= 31) {
          struct tm t = {0};
          t.tm_year = year - 1900;
          t.tm_mon  = month - 1;
          t.tm_mday = day;
          t.tm_hour = hour;
          t.tm_min  = min;
          t.tm_sec  = sec;

          setSystemTimeUTC(timegm_utc(&t), SRC_GPS);
          lastGpsSyncMillis = nowMs;
        }
      }
    } else {
      strcpy(gpsLat, "--");
      strcpy(gpsLon, "--");
    }
  }
}

// ================= HTML ESTÁTICO NA FLASH (PROGMEM) ======
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="pt-BR">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Minitorre Atômica JJY / WWVB</title>
<style>
  :root{--bg:#0f1115;--card:#181b22;--border:#262b36;--accent:#38bdf8;--ok:#4ade80;--warn:#facc15;--text:#e2e8f0;--muted:#94a3b8;}
  *{box-sizing:border-box;}
  body{font-family:system-ui,-apple-system,sans-serif;background:var(--bg);color:var(--text);margin:0;padding:16px;display:flex;justify-content:center;}
  .wrap{max-width:840px;width:100%;}
  header{display:flex;justify-content:space-between;align-items:center;margin-bottom:14px;flex-wrap:wrap;gap:8px;}
  h1{font-size:1.2rem;margin:0;color:var(--accent);}
  .badge{background:#1e293b;border:1px solid var(--border);padding:4px 10px;border-radius:99px;font-size:0.78rem;color:var(--ok);}
  .grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(340px,1fr));gap:12px;}
  .card{background:var(--card);border:1px solid var(--border);border-radius:10px;padding:14px;}
  .card h2{margin:0 0 10px 0;font-size:0.9rem;text-transform:uppercase;letter-spacing:0.05em;color:var(--accent);border-bottom:1px solid var(--border);padding-bottom:6px;}
  .clock-big{font-size:1.55rem;font-weight:700;font-variant-numeric:tabular-nums;color:#fff;margin:4px 0;}
  .clock-sub{font-size:0.95rem;color:var(--muted);font-variant-numeric:tabular-nums;margin-bottom:10px;}
  .kv{display:flex;justify-content:space-between;padding:5px 0;border-bottom:1px solid #20242e;font-size:0.86rem;gap:10px;}
  .kv:last-child{border-bottom:none;}
  .k{color:var(--muted);}
  .v{font-weight:600;text-align:right;word-break:break-all;}
  .nmea{background:#0b0d10;border:1px solid var(--border);padding:8px;border-radius:6px;font-family:monospace;font-size:0.78rem;color:#a5f3fc;white-space:pre-wrap;word-break:break-all;margin-block:8px 0;}
  select,input{width:100%;padding:9px;margin-top:6px;background:#0f1115;color:#fff;border:1px solid #334155;border-radius:6px;font-size:0.88rem;}
  .btns{display:flex;gap:8px;margin-top:8px;flex-wrap:wrap;}
  button{flex:1;background:#0284c7;color:#fff;border:none;padding:10px 8px;border-radius:6px;font-size:0.82rem;font-weight:600;cursor:pointer;}
  button.sec{background:#272c38;}
  button.warn{background:#b45309;}
  button.off{background:#7f1d1d;}
  button.active-rf{outline:2px solid var(--ok);background:#065f46;}
  button:active{opacity:0.85;}
  #toast{margin-bottom:10px;font-size:0.88rem;color:var(--ok);min-height:1.3em;text-align:center;font-weight:600;}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <h1>Minitorre Atômica JJY / WWVB (60 kHz)</h1>
    <span class="badge" id="srcBadge">Carregando...</span>
  </header>

  <div id="toast"></div>

  <div class="grid">
    <!-- CARD 1: TRANSMISSÃO RF 60 kHz -->
    <div class="card">
      <h2>Transmissor RF 60 kHz (Ponte H L9110S)</h2>
      <div class="kv"><span class="k">Protocolo Ativo</span><span class="v" id="rfModeLabel">--</span></div>
      <div class="kv"><span class="k">Estado da Janela</span><span class="v" id="txState">--</span></div>
      <div class="kv"><span class="k">Modulação / LED GPIO 2</span><span class="v" id="rfBit">--</span></div>
      <div class="btns">
        <button id="btnWwvb" onclick="setRf(1)">WWVB (Citizen MAO)</button>
        <button id="btnJjy" class="sec" onclick="setRf(2)">JJY (Japão +9)</button>
      </div>
      <div class="btns">
        <button id="btnCal" class="warn" onclick="setRf(3)">Calibrar (CW 100%)</button>
        <button id="btnOff" class="off" onclick="setRf(0)">Desligar RF</button>
      </div>
      <div class="btns">
        <button onclick="burst10()">Transmitir Agora (10 min)</button>
      </div>
      <div class="btns">
        <button id="btnPolSmart" class="sec" onclick="setPolicy(1)">Modo Inteligente (02h/03h/04h)</button>
        <button id="btnPolCont" class="sec" onclick="setPolicy(0)">Modo Contínuo (24h)</button>
      </div>
    </div>

    <!-- CARD 2: RELÓGIO E CASCATA -->
    <div class="card">
      <h2>Tempo & Cascata de Sincronismo</h2>
      <div class="clock-big" id="localTime">--:--:--</div>
      <div class="clock-sub" id="utcTime">Base RF: --/--/---- --:--:--</div>
      <div class="kv"><span class="k">Fonte Ativa</span><span class="v" id="srcName">--</span></div>
      <div class="kv"><span class="k">Último Sincronismo</span><span class="v" id="lastSync">--</span></div>
      <div class="kv"><span class="k">Fuso Local Salvo (NVS)</span><span class="v" id="tzLabel">--</span></div>
      <div class="kv"><span class="k">Endereço mDNS</span><span class="v">http://minitorre.local</span></div>
    </div>

    <!-- CARD 3: GERENCIADOR DE WI-FI DINÂMICO -->
    <div class="card">
      <h2>Conexão Wi-Fi (Salva na Flash)</h2>
      <div class="kv"><span class="k">Rede Conectada</span><span class="v" id="staInfo">--</span></div>
      <div class="kv"><span class="k">AP Direto (Fallback)</span><span class="v" id="apInfo">--</span></div>
      <div class="btns">
        <button class="sec" id="btnScan" onclick="scanWifi()">Buscar Redes Wi-Fi</button>
      </div>
      <select id="wifiList" onchange="document.getElementById('wifiSsid').value=this.value">
        <option value="">-- Clique em Buscar Redes ou digite abaixo --</option>
      </select>
      <input type="text" id="wifiSsid" placeholder="Nome da Rede (SSID)">
      <input type="password" id="wifiPass" placeholder="Senha do Wi-Fi (vazio se aberta)">
      <div class="btns">
        <button onclick="connectWifi()">Conectar e Salvar Wi-Fi</button>
      </div>
    </div>

    <!-- CARD 4: TELEMETRIA GPS & SAÚDE HARDWARE -->
    <div class="card">
      <h2>GPS (NEO-6M) & Hardware</h2>
      <div class="kv"><span class="k">Status Fix Satélite</span><span class="v" id="gpsFix">--</span></div>
      <div class="kv"><span class="k">Satélites / HDOP</span><span class="v" id="gpsSats">--</span></div>
      <div class="kv"><span class="k">Posição (Lat / Lon)</span><span class="v" id="gpsPos">--</span></div>
      <div class="kv"><span class="k">Sentenças OK / Erros CS</span><span class="v" id="gpsFrames">--</span></div>
      <div class="kv"><span class="k">Uptime / RAM / Temp</span><span class="v" id="hwHealth">--</span></div>
      <pre class="nmea" id="nmeaRaw">$GPRMC...</pre>
      <label class="k" for="tzSel" style="display:block;margin-top:8px;">Fuso Horário Local (NVS):</label>
      <select id="tzSel" onchange="saveTz(this.value)"></select>
      <div class="btns">
        <button class="sec" onclick="syncBrowser()">Hora Navegador</button>
        <button class="sec" onclick="forceNtp()">Forçar NTP</button>
      </div>
    </div>
  </div>
</div>

<script>
const tzZones = [
  [-480,"UTC-08:00 (Pacífico/LA)"],[-420,"UTC-07:00 (Denver)"],[-360,"UTC-06:00 (Chicago)"],
  [-300,"UTC-05:00 (Nova York)"],[-240,"UTC-04:00 (Campo Grande / Manaus / MAO)"],
  [-180,"UTC-03:00 (Brasília / São Paulo)"],[0,"UTC+00:00 (Londres / Lisboa)"],
  [60,"UTC+01:00 (Berlim / Paris)"],[540,"UTC+09:00 (Tóquio / Seul - JST)"]
];

function buildTzSelect(currentMins){
  const sel = document.getElementById('tzSel');
  if(sel.options.length > 0) { sel.value = currentMins; return; }
  tzZones.forEach(([m, label]) => {
    const opt = document.createElement('option');
    opt.value = m; opt.textContent = label;
    if(m === currentMins) opt.selected = true;
    sel.appendChild(opt);
  });
}

function showMsg(t){ document.getElementById('toast').innerText = t; }

function scanWifi(){
  const btn = document.getElementById('btnScan');
  btn.disabled = true;
  btn.innerText = 'Escaneando canais...';
  showMsg('Buscando redes 2.4 GHz em segundo plano...');
  pollScan();
}

function pollScan(){
  fetch('/api/wifi-scan').then(r=>r.json()).then(d=>{
    if(d.status === 'scanning'){
      setTimeout(pollScan, 600);
      return;
    }
    const btn = document.getElementById('btnScan');
    btn.disabled = false;
    btn.innerText = 'Buscar Redes Wi-Fi';
    const sel = document.getElementById('wifiList');
    sel.innerHTML = '<option value="">-- Selecione uma rede (' + d.networks.length + ' encontradas) --</option>';
    d.networks.forEach(n => {
      const opt = document.createElement('option');
      opt.value = n.ssid;
      opt.textContent = n.ssid + ' (' + n.rssi + ' dBm)' + (n.open ? ' [Aberta]' : ' [Senha]');
      sel.appendChild(opt);
    });
    showMsg('Varredura concluída: ' + d.networks.length + ' redes encontradas.');
  }).catch(()=>{
    document.getElementById('btnScan').disabled = false;
    document.getElementById('btnScan').innerText = 'Buscar Redes Wi-Fi';
  });
}

function connectWifi(){
  const ssid = document.getElementById('wifiSsid').value.trim();
  const pass = document.getElementById('wifiPass').value;
  if(!ssid){ showMsg('Informe ou selecione o nome da rede (SSID).'); return; }
  showMsg('Salvando na Flash e conectando em "' + ssid + '"...');
  const body = 'ssid=' + encodeURIComponent(ssid) + '&pass=' + encodeURIComponent(pass);
  fetch('/set-wifi', {
    method: 'POST',
    headers: {'Content-Type': 'application/x-www-form-urlencoded'},
    body: body
  }).then(r=>r.text()).then(t=>{
    showMsg(t);
    setTimeout(fetchStatus, 2500);
  });
}

function setRf(mode){
  fetch('/set-rf?mode='+mode).then(r=>r.text()).then(t=>{ showMsg(t); fetchStatus(); });
}
function setPolicy(pol){
  fetch('/set-policy?pol='+pol).then(r=>r.text()).then(t=>{ showMsg(t); fetchStatus(); });
}
function burst10(){
  fetch('/burst-10').then(r=>r.text()).then(t=>{ showMsg(t); fetchStatus(); });
}
function saveTz(mins){
  fetch('/set-tz?offset='+mins).then(r=>r.text()).then(t=>{ showMsg(t); fetchStatus(); });
}
function syncBrowser(){
  const ep = Math.floor(Date.now()/1000);
  fetch('/set-time?epoch='+ep).then(r=>r.text()).then(t=>{ showMsg(t); fetchStatus(); });
}
function forceNtp(){
  showMsg('Consultando servidores NTP...');
  fetch('/force-ntp').then(r=>r.text()).then(t=>{ showMsg(t); fetchStatus(); });
}

function fetchStatus(){
  fetch('/api/status').then(r=>r.json()).then(d=>{
    document.getElementById('srcBadge').innerText = d.srcShort;
    document.getElementById('rfModeLabel').innerText = d.rfModeLabel;
    document.getElementById('txState').innerText = d.txState;
    document.getElementById('rfBit').innerText = d.rfBit;

    ['btnOff','btnWwvb','btnJjy','btnCal'].forEach(id=>document.getElementById(id).classList.remove('active-rf'));
    if(d.rfMode===0) document.getElementById('btnOff').classList.add('active-rf');
    if(d.rfMode===1) document.getElementById('btnWwvb').classList.add('active-rf');
    if(d.rfMode===2) document.getElementById('btnJjy').classList.add('active-rf');
    if(d.rfMode===3) document.getElementById('btnCal').classList.add('active-rf');

    document.getElementById('btnPolSmart').classList.toggle('active-rf', d.txPolicy===1);
    document.getElementById('btnPolCont').classList.toggle('active-rf', d.txPolicy===0);

    document.getElementById('localTime').innerText = d.localTime;
    document.getElementById('utcTime').innerText = 'Base RF: ' + d.utcTime;
    document.getElementById('srcName').innerText = d.srcName;
    document.getElementById('lastSync').innerText = d.lastSync;
    document.getElementById('tzLabel').innerText = d.tzLabel;

    document.getElementById('gpsFix').innerText = d.gpsFix ? 'TRAVADO (Valid A)' : 'BUSCANDO (Void V)';
    document.getElementById('gpsFix').style.color = d.gpsFix ? '#4ade80' : '#facc15';
    document.getElementById('gpsSats').innerText = d.gpsSats + ' sats | HDOP: ' + d.gpsHdop;
    document.getElementById('gpsPos').innerText = d.gpsPos;
    document.getElementById('gpsFrames').innerText = d.gpsOk + ' OK / ' + d.gpsErr + ' err';
    document.getElementById('nmeaRaw').innerText = d.nmeaRaw;

    document.getElementById('staInfo').innerText = d.staInfo + ' (' + d.rssi + ')';
    document.getElementById('apInfo').innerText = d.apInfo;
    document.getElementById('hwHealth').innerText = d.uptime + ' | ' + d.heapFree + ' KB | ' + d.tempC + ' °C';

    const ssidInput = document.getElementById('wifiSsid');
    if(!ssidInput.value && d.savedSsid) ssidInput.value = d.savedSsid;

    buildTzSelect(d.tzOffset);
  }).catch(()=>{ document.getElementById('srcBadge').innerText = 'Reconectando...'; });
}

fetchStatus();
setInterval(fetchStatus, 1000);
</script>
</body>
</html>
)rawliteral";

// ================= ROTAS DA PÁGINA E API JSON ============
void handleRoot() {
  server.send_P(200, "text/html", INDEX_HTML);
}

String escapeJson(const String& s) {
  String out;
  out.reserve(s.length() + 4);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c >= 32) out += c;
  }
  return out;
}

void handleWifiScan() {
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_FAILED) {
    WiFi.scanNetworks(true);
    wifiScanRunning = true;
    server.send(200, "application/json", "{\"status\":\"scanning\",\"networks\":[]}");
    return;
  }
  if (n == WIFI_SCAN_RUNNING) {
    server.send(200, "application/json", "{\"status\":\"scanning\",\"networks\":[]}");
    return;
  }

  wifiScanRunning = false;
  String json = "{\"status\":\"done\",\"networks\":[";
  bool first = true;
  for (int i = 0; i < n; i++) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;
    if (!first) json += ",";
    first = false;
    json += "{\"ssid\":\"" + escapeJson(ssid) + "\",";
    json += "\"rssi\":" + String(WiFi.RSSI(i)) + ",";
    json += "\"open\":" + String(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "true" : "false") + "}";
  }
  json += "]}";
  WiFi.scanDelete();
  server.send(200, "application/json", json);
}

void handleSetWifi() {
  if (!server.hasArg("ssid")) {
    server.send(400, "text/plain", "SSID ausente.");
    return;
  }
  String newSsid = server.arg("ssid");
  String newPass = server.hasArg("pass") ? server.arg("pass") : "";
  newSsid.trim();

  if (newSsid.length() == 0) {
    server.send(400, "text/plain", "SSID inválido.");
    return;
  }

  savedSsid = newSsid;
  savedPass = newPass;

  prefs.begin("minitorre", false);
  prefs.putString("wifi_ssid", savedSsid);
  prefs.putString("wifi_pass", savedPass);
  prefs.end();

  WiFi.disconnect(false);
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  lastNtpSyncMillis = 0;

  server.send(200, "text/plain", "Credenciais salvas na Flash! Conectando em \"" + savedSsid + "\"...");
}

void handleApiStatus() {
  time_t now;
  time(&now);
  bool synced = (now > 1700000000);

  struct tm utcInfo, localInfo;
  gmtime_r(&now, &utcInfo);
  time_t localEpoch = now + (tzOffsetMinutes * 60);
  gmtime_r(&localEpoch, &localInfo);

  char bufUtc[36], bufLocal[36];
  strftime(bufUtc, sizeof(bufUtc), "%d/%m/%Y %H:%M:%S UTC", &utcInfo);
  strftime(bufLocal, sizeof(bufLocal), "%d/%m/%Y %H:%M:%S", &localInfo);

  unsigned long upSec = millis() / 1000;
  char upBuf[24];
  snprintf(upBuf, sizeof(upBuf), "%luh %02lum %02lus", upSec / 3600, (upSec % 3600) / 60, upSec % 60);

  char syncAgeBuf[24];
  if (lastAnySyncMillis == 0) strcpy(syncAgeBuf, "Nunca");
  else snprintf(syncAgeBuf, sizeof(syncAgeBuf), "há %lus", (millis() - lastAnySyncMillis) / 1000);

  const char* srcShort = "AGUARDANDO";
  if (currentSource == SRC_GPS) srcShort = "GPS ATIVO";
  else if (currentSource == SRC_NTP) srcShort = "NTP ATIVO";
  else if (currentSource == SRC_WIFI_LOCAL) srcShort = "WI-FI LOCAL";
  else if (currentSource == SRC_ESP_HOLDOVER) srcShort = "HOLDOVER ESP32";

  String staInfo = (WiFi.status() == WL_CONNECTED)
    ? (WiFi.SSID() + " - " + WiFi.localIP().toString())
    : ("Desconectado (" + savedSsid + ")");
  String rssiStr = (WiFi.status() == WL_CONNECTED) ? (String(WiFi.RSSI()) + " dBm") : "--";
  String apInfo  = String(AP_SSID) + " (" + WiFi.softAPIP().toString() + ")";

  String cleanNmea = escapeJson(String(lastRawNmea));

  char json[1220];
  snprintf(json, sizeof(json),
    "{\"srcShort\":\"%s\",\"srcName\":\"%s\",\"utcTime\":\"%s\",\"localTime\":\"%s\","
    "\"lastSync\":\"%s\",\"tzLabel\":\"%s\",\"tzOffset\":%d,"
    "\"rfMode\":%d,\"rfModeLabel\":\"%s\",\"txPolicy\":%d,\"txState\":\"%s\",\"rfBit\":\"%s\","
    "\"gpsFix\":%s,\"gpsSats\":%d,\"gpsHdop\":\"%.1f\",\"gpsPos\":\"%s / %s\","
    "\"gpsOk\":%lu,\"gpsErr\":%lu,\"nmeaRaw\":\"%s\","
    "\"staInfo\":\"%s\",\"rssi\":\"%s\",\"apInfo\":\"%s\",\"savedSsid\":\"%s\",\"uptime\":\"%s\","
    "\"heapFree\":%u,\"tempC\":\"%.1f\"}",
    srcShort,
    getSourceName(currentSource),
    synced ? bufUtc : "Aguardando sincronismo...",
    synced ? bufLocal : "--:--:--",
    syncAgeBuf,
    formatUtcOffset(tzOffsetMinutes).c_str(),
    tzOffsetMinutes,
    (int)rfMode,
    getRfModeName(rfMode),
    (int)txPolicy,
    txStateLabel,
    currentBitLabel,
    gpsFixValid ? "true" : "false",
    gpsSatellites,
    gpsHdop,
    gpsLat, gpsLon,
    gpsValidSentences,
    gpsBadChecksums,
    cleanNmea.c_str(),
    escapeJson(staInfo).c_str(),
    rssiStr.c_str(),
    apInfo.c_str(),
    escapeJson(savedSsid).c_str(),
    upBuf,
    ESP.getFreeHeap() / 1024,
    temperatureRead()
  );

  server.send(200, "application/json", json);
}

void handleSetRf() {
  if (!server.hasArg("mode")) { server.send(400, "text/plain", "Parâmetro ausente."); return; }
  int m = server.arg("mode").toInt();
  if (m >= 0 && m <= 3) {
    rfMode = (RfMode)m;
    lastEncodedMinute = -1;
    if (rfMode == RF_WWVB || rfMode == RF_JJY) {
      triggerBurst10Min(); // Abre 10 min imediatos ao selecionar protocolo
    }
    prefs.begin("minitorre", false);
    prefs.putInt("rf_mode", m);
    prefs.end();
    server.send(200, "text/plain", String("Modo RF alterado: ") + getRfModeName(rfMode));
  } else {
    server.send(400, "text/plain", "Modo inválido.");
  }
}

void handleSetPolicy() {
  if (!server.hasArg("pol")) { server.send(400, "text/plain", "Parâmetro ausente."); return; }
  int p = server.arg("pol").toInt();
  if (p == 0 || p == 1) {
    txPolicy = (TxPolicy)p;
    if (txPolicy == TX_SMART) triggerBurst10Min();
    prefs.begin("minitorre", false);
    prefs.putInt("tx_policy", p);
    prefs.end();
    server.send(200, "text/plain", p == 1 ? "Modo Inteligente ativado (burst 10m + 02h/03h/04h)." : "Modo Contínuo 24h ativado.");
  } else {
    server.send(400, "text/plain", "Política inválida.");
  }
}

void handleBurst10() {
  if (rfMode == RF_OFF) rfMode = RF_WWVB;
  triggerBurst10Min();
  server.send(200, "text/plain", "Transmissão ativada pelos próximos 10 minutos!");
}

void handleSetTz() {
  if (!server.hasArg("offset")) { server.send(400, "text/plain", "Parâmetro ausente."); return; }
  int newOffset = server.arg("offset").toInt();
  if (newOffset >= -720 && newOffset <= 840) {
    tzOffsetMinutes = newOffset;
    prefs.begin("minitorre", false);
    prefs.putInt("tz_offset", tzOffsetMinutes);
    prefs.end();
    server.send(200, "text/plain", "Fuso salvo na Flash: " + formatUtcOffset(tzOffsetMinutes));
  } else {
    server.send(400, "text/plain", "Fuso inválido.");
  }
}

void handleSetTime() {
  if (!server.hasArg("epoch")) { server.send(400, "text/plain", "Parâmetro ausente."); return; }
  if (currentSource == SRC_GPS && (millis() - lastGpsSyncMillis < GPS_TTL_MS)) {
    server.send(200, "text/plain", "Ignorado: GPS ativo tem prioridade máxima.");
    return;
  }
  time_t browserEpoch = (time_t)strtoull(server.arg("epoch").c_str(), nullptr, 10);
  if (browserEpoch > 1700000000) {
    setSystemTimeUTC(browserEpoch, SRC_WIFI_LOCAL);
    lastWifiSyncMillis = millis();
    server.send(200, "text/plain", "Hora ajustada via Wi-Fi local!");
  } else {
    server.send(400, "text/plain", "Timestamp inválido.");
  }
}

void handleForceNtp() {
  if (WiFi.status() != WL_CONNECTED) { server.send(200, "text/plain", "Roteador desconectado."); return; }
  configTime(0, 0, NTP_SERVER_1, NTP_SERVER_2);
  struct tm timeinfo;
  if (getLocalTime(&timeinfo, 1500)) {
    lastNtpSyncMillis = millis();
    if (currentSource != SRC_GPS) {
      currentSource = SRC_NTP;
      lastAnySyncMillis = millis();
    }
    server.send(200, "text/plain", "NTP consultado com sucesso!");
  } else {
    server.send(200, "text/plain", "Falha/Timeout ao consultar NTP.");
  }
}

// ================= MÁQUINA DE ESTADOS DA CASCATA =========
void updateTimeCascade() {
  unsigned long nowMs = millis();

  while (gpsSerial.available() > 0) {
    char c = (char)gpsSerial.read();
    gpsBytesRead++;

    if (c == '$') {
      nmeaIdx = 0;
      nmeaBuffer[nmeaIdx++] = c;
    } else if (c == '\r' || c == '\n') {
      if (nmeaIdx > 6) {
        nmeaBuffer[nmeaIdx] = '\0';
        parseNmeaSentence(nmeaBuffer, nowMs);
      }
      nmeaIdx = 0;
    } else if (nmeaIdx < sizeof(nmeaBuffer) - 1) {
      nmeaBuffer[nmeaIdx++] = c;
    }
  }

  if (currentSource == SRC_GPS && (nowMs - lastGpsSyncMillis < GPS_TTL_MS)) return;

  if (WiFi.status() == WL_CONNECTED) {
    if (lastNtpSyncMillis == 0 || (nowMs - lastNtpSyncMillis >= NTP_TTL_MS)) {
      struct tm timeinfo;
      if (getLocalTime(&timeinfo, 200)) {
        time_t nowEpoch;
        time(&nowEpoch);
        if (nowEpoch > 1700000000) {
          currentSource = SRC_NTP;
          lastNtpSyncMillis = nowMs;
          lastAnySyncMillis = nowMs;
          return;
        }
      }
    } else if (currentSource == SRC_NTP) {
      return;
    }
  }

  if (currentSource == SRC_WIFI_LOCAL && (nowMs - lastWifiSyncMillis < NTP_TTL_MS)) return;

  time_t sysNow;
  time(&sysNow);
  if (sysNow > 1700000000 && currentSource != SRC_NONE) {
    currentSource = SRC_ESP_HOLDOVER;
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LOW);

  gpsSerial.begin(9600, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
  setupCarrier60kHz();

  // Detecta 3 religamentos rápidos (< 10s) para resetar apenas as credenciais Wi-Fi
  prefs.begin("minitorre", false);
  int bootCount = prefs.getInt("boot_cnt", 0) + 1;
  if (bootCount >= 3) {
    Serial.println("\n[RESET WIFI] 3 religamentos detectados! Limpando credenciais Wi-Fi...");
    prefs.putInt("boot_cnt", 0);
    prefs.putString("wifi_ssid", "");
    prefs.putString("wifi_pass", "");
    bootCountCleared = true;
  } else {
    prefs.putInt("boot_cnt", bootCount);
  }

  tzOffsetMinutes = prefs.getInt("tz_offset", -240);
  rfMode          = (RfMode)prefs.getInt("rf_mode", (int)RF_WWVB);
  txPolicy        = (TxPolicy)prefs.getInt("tx_policy", (int)TX_SMART);
  savedSsid       = prefs.getString("wifi_ssid", DEFAULT_WIFI_SSID);
  savedPass       = prefs.getString("wifi_pass", DEFAULT_WIFI_PASS);
  prefs.end();

  configTime(0, 0, NTP_SERVER_1, NTP_SERVER_2);

  WiFi.mode(WIFI_AP_STA);
  delay(100);
  WiFi.softAP(AP_SSID, AP_PASS);
  if (savedSsid.length() > 0) {
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  }

  Serial.println("\n=== MINITORRE ATOMICA 60 kHz (VERSAO FINAL COMPLETA) ===");
  Serial.print("IP AP Direto: http://");
  Serial.println(WiFi.softAPIP());

  unsigned long startAttempt = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startAttempt < 8000) {
    delay(250);
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("IP Roteador: http://");
    Serial.println(WiFi.localIP());
  }

  if (MDNS.begin(MDNS_HOST)) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("mDNS ativo: http://minitorre.local");
  }

  server.on("/", handleRoot);
  server.on("/api/status", handleApiStatus);
  server.on("/api/wifi-scan", handleWifiScan);
  server.on("/set-wifi", HTTP_POST, handleSetWifi);
  server.on("/set-rf", handleSetRf);
  server.on("/set-policy", handleSetPolicy);
  server.on("/burst-10", handleBurst10);
  server.on("/set-tz", handleSetTz);
  server.on("/set-time", handleSetTime);
  server.on("/force-ntp", handleForceNtp);
  server.begin();
}

void loop() {
  // Após 10 segundos ligado normalmente, zera o contador de religamentos rápidos
  if (!bootCountCleared && millis() > 10000) {
    bootCountCleared = true;
    prefs.begin("minitorre", false);
    prefs.putInt("boot_cnt", 0);
    prefs.end();
  }

  updateTimeCascade();
  updateRfModulation();
  server.handleClient();
}