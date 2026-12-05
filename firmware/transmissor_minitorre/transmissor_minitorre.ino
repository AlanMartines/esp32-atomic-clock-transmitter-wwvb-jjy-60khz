#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <HardwareSerial.h>
#include <Preferences.h>
#include <time.h>
#include <sys/time.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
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

// GPS PPS (pulse-per-second) -- OPCIONAL. Só funciona se a sua placa
// GY-GPS6MV2 expuser o pad/pino PPS (confira o silkscreen da placa; nem toda
// variante do GY-NEO6MV2 traz isso no header de 4 pinos). Sem fiar nada
// aqui, o firmware cai sozinho no comportamento antigo (NMEA apenas).
static const int GPS_PPS_PIN = 4; // Ligar no pino/pad PPS do GPS, se existir

// ================= CONFIGURAÇÕES DO GPS (NATIVO) =========
HardwareSerial gpsSerial(2);
char nmeaBuffer[100];
char lastRawNmea[100] = "Aguardando dados do GPS...";
uint8_t nmeaIdx = 0;

int gpsSatellites = 0;
bool gpsFixValid = false;
float gpsHdop = 99.9;
float gpsAltM = 0.0;
float gpsSpeedKmh = 0.0;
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
unsigned long lastWifiReconnectAttempt = 0;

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
unsigned long calEndMillis = 0;
bool startupBurstTriggered = false;
int lastAutoScheduleKey = -1;

uint8_t currentFrame[60];
int lastEncodedMinute = -1;
int currentSecond = 0;
char currentBitLabel[32] = "OFF";
char txStateLabel[44] = "Aguardando...";
char frameSummary[64] = "--";
uint32_t carrierDutyNow = 0xFFFFFFFF; // forca a 1a chamada de setCarrierDuty() a aplicar
bool windowPermittedNow = false;

// ================= PPS (GPS pulse-per-second) =============
// A sentença NMEA sozinha chega dezenas de ms depois da borda real do
// segundo (latência de baud + tempo de cálculo do fix no GPS). O pulso PPS
// marca a borda com poucos microssegundos de incerteza. Como os bits do
// WWVB/JJY são definidos por cortes de 200/500/800ms, essa borda mais exata
// reduz o jitter do início de cada segundo. A ISR só salva o timestamp e
// marca uma flag -- todo o resto acontece fora da interrupção.
static const unsigned long PPS_STALE_MS = 1500; // sem pulso há mais que isso = PPS ausente/não confiável

portMUX_TYPE ppsMux = portMUX_INITIALIZER_UNLOCKED;
volatile int64_t ppsEdgeUsIsr = 0;
volatile bool ppsPendingIsr = false;
volatile uint32_t ppsPulseCountIsr = 0; // conta pulsos reais p/ a UI animar a cada um, nao so mostrar "travado"

int64_t lastPpsEdgeUs = -1;
unsigned long lastPpsMillis = 0;
bool ppsEverSeen = false;

void IRAM_ATTR onPpsRising() {
  int64_t now = esp_timer_get_time();
  portENTER_CRITICAL_ISR(&ppsMux);
  ppsEdgeUsIsr  = now;
  ppsPendingIsr = true;
  ppsPulseCountIsr++;
  portEXIT_CRITICAL_ISR(&ppsMux);
}

uint32_t ppsPulseCount = 0;

void pollPpsEdge() {
  if (!ppsPendingIsr) return;
  int64_t edge;
  uint32_t count;
  portENTER_CRITICAL(&ppsMux);
  edge  = ppsEdgeUsIsr;
  count = ppsPulseCountIsr;
  ppsPendingIsr = false;
  portEXIT_CRITICAL(&ppsMux);
  lastPpsEdgeUs  = edge;
  lastPpsMillis  = millis();
  ppsEverSeen    = true;
  ppsPulseCount  = count;
}

bool isPpsFresh() {
  return ppsEverSeen && ((millis() - lastPpsMillis) < PPS_STALE_MS);
}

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
const unsigned long CAL_MAX_MS   = 900000UL; // 15 minutos de segurança no modo CW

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

// ================= NIVEIS DE AMPLITUDE DA PORTADORA =======
// WWVB e JJY NAO cortam a portadora a zero no segundo-marca -- reduzem a
// amplitude (NIST: reducao de ~17dB / razao ~1/7 desde 2005, antes 10dB;
// NICT: reducao a ~10% da amplitude). Um corte total (0V) e uma
// simplificacao que se afasta da especificacao oficial e pode atrapalhar
// receptores mais exigentes.
//
// O driver gera a propria portadora via PWM diferencial (LEDC 60kHz, 8
// bits), entao a "amplitude" que o tanque LC enxerga e a componente
// fundamental da onda quadrada de razao ciclica D, cuja amplitude relativa
// a 50% de duty (plena potencia) e sin(pi*D)/sin(pi*0.5) = sin(pi*D). Os
// duties reduzidos abaixo foram escolhidos resolvendo sin(pi*D) para a
// razao de amplitude alvo, mantendo os dois canais em contra-fase (mesmo
// hpoint 0/128 de sempre, so' com duty menor) para nao perder a excursao
// diferencial na faixa de 60kHz.
const uint32_t CARRIER_DUTY_FULL     = 128; // 50% duty => sin(pi*0.5)=1 (0 dB, referencia)
const uint32_t CARRIER_DUTY_OFF      = 0;   // portadora totalmente desligada (standby real)
const uint32_t CARRIER_DUTY_WWVB_LOW = 12;  // sin(pi*12/256) ~= 0.147 (~ -16.7 dB, ~1/7 da amplitude)
const uint32_t CARRIER_DUTY_JJY_LOW  = 8;   // sin(pi*8/256)  ~= 0.098 (~ -20.2 dB, ~1/10 da amplitude)
// Nota: os valores de reducao (-17dB WWVB / ~10% JJY) vem da especificacao
// publicada pelo NIST/NICT; a calibracao fina pode ser conferida no "Modo
// Calibracao (CW 100%)" com o calibrador de ressonancia (ver docs/esquema_ligacao.md).

inline void setCarrierDuty(uint32_t duty) {
  if (duty == carrierDutyNow) return;
  carrierDutyNow = duty;
  ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_0, duty);
  ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_0);
  ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1, duty);
  ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_1);

  // Espelha no LED azul da placa (GPIO 2) o nivel de plena potencia (igual
  // ao comportamento anterior: pisca 0,2/0,5/0,8s conforme o bit), mesmo a
  // portadora agora nao indo a zero nos trechos "apagados" do LED.
  digitalWrite(STATUS_LED_PIN, (duty == CARRIER_DUTY_FULL) ? HIGH : LOW);
}

// Mantido por compatibilidade com os pontos que so' precisam ligar/desligar
// totalmente a portadora (standby, aguardando hora, janela pausada, etc.).
inline void setCarrierOutput(bool on) {
  setCarrierDuty(on ? CARRIER_DUTY_FULL : CARRIER_DUTY_OFF);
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
  int fullYear = utc->tm_year + 1900;
  int year = fullYear % 100;
  bool leap = isLeapYear(fullYear);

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

  currentFrame[55] = leap ? 1 : 0;

  snprintf(frameSummary, sizeof(frameSummary),
           "UTC %02d:%02d | DOY %03d | Ano %02d | Bissexto: %s",
           hour, min, doy, year, leap ? "Sim" : "Não");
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

  snprintf(frameSummary, sizeof(frameSummary),
           "JST %02d:%02d | DOY %03d | Ano %02d | PA1:%d PA2:%d",
           hour, min, doy, year, pa1, pa2);
}

// ================= MODULADOR EM TEMPO REAL (60 kHz) ======
void triggerBurst10Min() {
  burstEndMillis = millis() + BURST_DUR_MS;
}

void updateRfModulation() {
  unsigned long nowMs = millis();
  pollPpsEdge();

  if (rfMode == RF_OFF) {
    windowPermittedNow = false;
    setCarrierOutput(false);
    strcpy(currentBitLabel, "DESLIGADO");
    strcpy(txStateLabel, "Standby (RF Desligado)");
    strcpy(frameSummary, "Portadora desligada");
    return;
  }

  if (rfMode == RF_CAL) {
    if (calEndMillis > 0 && nowMs > calEndMillis) {
      rfMode = RF_WWVB;
      calEndMillis = 0;
      lastEncodedMinute = -1;
    } else {
      windowPermittedNow = true;
      setCarrierOutput(true);
      unsigned long remCal = (calEndMillis > nowMs) ? ((calEndMillis - nowMs) / 1000) : 0;
      strcpy(currentBitLabel, "CW 100% (SINTONIA)");
      snprintf(txStateLabel, sizeof(txStateLabel), "Calibração CW (%lum %02lus rest.)", remCal / 60, remCal % 60);
      strcpy(frameSummary, "Portadora pura 60.000 Hz sem modulação");
      return;
    }
  }

  struct timeval tv;
  gettimeofday(&tv, nullptr);

  if (tv.tv_sec < 1700000000) {
    windowPermittedNow = false;
    setCarrierOutput(false);
    strcpy(currentBitLabel, "AGUARD. HORA");
    strcpy(txStateLabel, "Bloqueado até sincronizar hora");
    strcpy(frameSummary, "Aguardando referência válida...");
    return;
  }

  if (!startupBurstTriggered) {
    startupBurstTriggered = true;
    triggerBurst10Min();
  }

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

  windowPermittedNow = allowTx;

  struct tm utc;
  gmtime_r(&tv.tv_sec, &utc);
  currentSecond = utc.tm_sec;

  int frameKey = (utc.tm_hour * 60 + utc.tm_min) * 10 + (int)rfMode;
  if (frameKey != lastEncodedMinute) {
    lastEncodedMinute = frameKey;
    if (rfMode == RF_WWVB) buildWwvbFrame(&utc);
    else if (rfMode == RF_JJY) buildJjyFrame(tv.tv_sec);
  }

  if (!allowTx) {
    setCarrierOutput(false);
    strcpy(currentBitLabel, "PAUSADO (JANELA)");
    return;
  }

  uint8_t symbol = currentFrame[currentSecond];

  // Com PPS disponível e recente, a borda do segundo vem do pulso físico do
  // GPS (poucos µs de incerteza) em vez do tv_usec do gettimeofday (que
  // carrega a latência/jitter do parsing das sentenças NMEA, de dezenas de
  // ms). currentSecond continua vindo do NMEA/RTC normalmente -- o PPS só
  // refina O INSTANTE em que esse segundo começou.
  int ms;
  if (isPpsFresh()) {
    int64_t deltaUs = esp_timer_get_time() - lastPpsEdgeUs;
    if (deltaUs < 0) deltaUs = 0;
    ms = (int)(deltaUs / 1000);
    if (ms > 999) ms = 999; // guarda contra um pulso de PPS perdido
  } else {
    ms = tv.tv_usec / 1000;
  }

  if (rfMode == RF_WWVB) {
    int offDurationMs = (symbol == 0) ? 200 : ((symbol == 1) ? 500 : 800);
    setCarrierDuty((ms >= offDurationMs) ? CARRIER_DUTY_FULL : CARRIER_DUTY_WWVB_LOW);
    snprintf(currentBitLabel, sizeof(currentBitLabel), "S%02d: %s (-%dms)",
             currentSecond, (symbol == 2) ? "MARCADOR P" : (symbol == 1 ? "BIT 1" : "BIT 0"), offDurationMs);
  } else {
    int onDurationMs = (symbol == 0) ? 800 : ((symbol == 1) ? 500 : 200);
    setCarrierDuty((ms < onDurationMs) ? CARRIER_DUTY_FULL : CARRIER_DUTY_JJY_LOW);
    snprintf(currentBitLabel, sizeof(currentBitLabel), "S%02d: %s (+%dms)",
             currentSecond, (symbol == 2) ? "MARCADOR M" : (symbol == 1 ? "BIT 1" : "BIT 0"), onDurationMs);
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

const char* getResetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "Power-On";
    case ESP_RST_SW:       return "SW Reset";
    case ESP_RST_PANIC:    return "Panic";
    case ESP_RST_WDT:      return "Watchdog";
    case ESP_RST_BROWNOUT: return "Brownout";
    default:               return "Boot";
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
    char satStr[8], hdopStr[10], altStr[12];
    if (getNmeaField(line, 7, satStr, sizeof(satStr)) && satStr[0] != '\0') {
      gpsSatellites = atoi(satStr);
    }
    if (getNmeaField(line, 8, hdopStr, sizeof(hdopStr)) && hdopStr[0] != '\0') {
      gpsHdop = atof(hdopStr);
    }
    if (getNmeaField(line, 9, altStr, sizeof(altStr)) && altStr[0] != '\0') {
      gpsAltM = atof(altStr);
    }
    return;
  }

  if (strncmp(line + 3, "RMC,", 4) == 0) {
    char timeStr[16], statusStr[4], dateStr[10], latVal[14], ns[3], lonVal[14], ew[3], spdStr[12];
    getNmeaField(line, 1, timeStr, sizeof(timeStr));
    getNmeaField(line, 2, statusStr, sizeof(statusStr));
    getNmeaField(line, 9, dateStr, sizeof(dateStr));

    gpsFixValid = (statusStr[0] == 'A');

    if (gpsFixValid) {
      getNmeaField(line, 3, latVal, sizeof(latVal));
      getNmeaField(line, 4, ns, sizeof(ns));
      getNmeaField(line, 5, lonVal, sizeof(lonVal));
      getNmeaField(line, 6, ew, sizeof(ew));
      getNmeaField(line, 7, spdStr, sizeof(spdStr));
      if (latVal[0] != '\0') snprintf(gpsLat, sizeof(gpsLat), "%s %s", latVal, ns);
      if (lonVal[0] != '\0') snprintf(gpsLon, sizeof(gpsLon), "%s %s", lonVal, ew);
      if (spdStr[0] != '\0') gpsSpeedKmh = atof(spdStr) * 1.852f;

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
      gpsSpeedKmh = 0.0;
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
<title>Minitorre Atômica 60 kHz — WWVB / JJY</title>
<style>
  :root{
    --bg:#080b10;--card:#10151e;--card2:#161e2b;--border:#212c3e;
    --accent:#38bdf8;--ok:#34d399;--warn:#fbbf24;--err:#f87171;
    --text:#f1f5f9;--muted:#94a3b8;
  }
  *{box-sizing:border-box;}
  body{font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;background:radial-gradient(circle at top,#111827 0%,#080b10 65%);color:var(--text);margin:0;padding:16px 12px;display:flex;justify-content:center;min-height:100vh;}
  .wrap{max-width:980px;width:100%;}
  header{display:flex;justify-content:space-between;align-items:center;margin-bottom:12px;padding:12px 16px;background:var(--card);border:1px solid var(--border);border-radius:12px;flex-wrap:wrap;gap:10px;}
  .brand{display:flex;align-items:center;gap:10px;}
  .brand svg{width:24px;height:24px;color:var(--accent);flex-shrink:0;}
  h1{font-size:1.1rem;margin:0;letter-spacing:-0.01em;color:#fff;}
  .sub-h{font-size:0.75rem;color:var(--muted);}
  .status-pills{display:flex;align-items:center;gap:8px;flex-wrap:wrap;}
  .pill{display:inline-flex;align-items:center;gap:6px;background:#0c1322;border:1px solid var(--border);padding:5px 11px;border-radius:99px;font-size:0.75rem;font-weight:600;color:var(--ok);}
  .led-dot{width:9px;height:9px;border-radius:50%;background:#334155;transition:all .1s;}
  .led-dot.on{background:#38bdf8;box-shadow:0 0 10px #38bdf8,0 0 18px #38bdf8;}
  #toast{margin-bottom:10px;font-size:0.83rem;color:var(--ok);min-height:1.2em;text-align:center;font-weight:600;}
  .grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(380px,1fr));gap:14px;}
  @media(max-width:440px){.grid{grid-template-columns:1fr;}}
  .card{background:var(--card);border:1px solid var(--border);border-radius:12px;padding:15px;box-shadow:0 8px 24px rgba(0,0,0,.28);}
  .card.full{grid-column:1 / -1;}
  .card-hd{display:flex;align-items:center;justify-content:space-between;margin:0 0 12px 0;padding-bottom:8px;border-bottom:1px solid var(--border);gap:8px;flex-wrap:wrap;}
  .card-hd h2{display:flex;align-items:center;gap:7px;margin:0;font-size:0.82rem;text-transform:uppercase;letter-spacing:0.06em;color:var(--accent);}
  .card-hd svg{width:16px;height:16px;color:var(--accent);}
  .tag{font-size:0.72rem;color:var(--muted);background:var(--card2);padding:2px 8px;border-radius:6px;border:1px solid var(--border);}
  .clock-hero{background:linear-gradient(135deg,#0d1526,#151f32);border:1px solid var(--border);border-radius:10px;padding:12px 14px;margin-bottom:10px;display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;}
  .clock-big{font-size:1.72rem;font-weight:800;font-variant-numeric:tabular-nums;color:#fff;letter-spacing:0.02em;}
  .clock-date{font-size:0.8rem;color:var(--accent);font-weight:600;}
  .clock-sub{font-size:0.8rem;color:var(--muted);font-variant-numeric:tabular-nums;text-align:right;}
  .kv{display:flex;justify-content:space-between;align-items:center;padding:6px 0;border-bottom:1px solid rgba(33,44,62,.65);font-size:0.83rem;gap:10px;}
  .kv:last-child{border-bottom:none;}
  .k{color:var(--muted);}
  .v{font-weight:600;text-align:right;word-break:break-word;color:#e2e8f0;}
  .badge-inline{display:inline-block;padding:1px 6px;border-radius:4px;font-size:0.72rem;margin-left:5px;}
  .q-good{background:rgba(52,211,153,.15);color:#34d399;border:1px solid rgba(52,211,153,.35);}
  .q-mid{background:rgba(251,191,36,.15);color:#fbbf24;border:1px solid rgba(251,191,36,.35);}
  .q-bad{background:rgba(248,113,113,.15);color:#f87171;border:1px solid rgba(248,113,113,.35);}
  .prog-wrap{width:100%;height:6px;background:#0a0e16;border-radius:99px;overflow:hidden;margin:8px 0 4px 0;border:1px solid var(--border);}
  .prog-bar{height:100%;width:0%;background:linear-gradient(90deg,var(--accent),var(--ok));transition:width .4s ease;}
  .nmea{background:#06090e;border:1px solid var(--border);padding:8px 10px;border-radius:8px;font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:0.74rem;color:#7dd3fc;white-space:pre-wrap;word-break:break-all;margin-top:8px;}
  select,input{width:100%;padding:9px 10px;margin-top:6px;background:#080b10;color:#fff;border:1px solid #2b384d;border-radius:8px;font-size:0.83rem;outline:none;}
  select:focus,input:focus{border-color:var(--accent);}
  .btns{display:flex;gap:8px;margin-top:8px;flex-wrap:wrap;}
  button{flex:1;background:#0284c7;color:#fff;border:1px solid rgba(255,255,255,.08);padding:9px 10px;border-radius:8px;font-size:0.79rem;font-weight:600;cursor:pointer;transition:all .15s;}
  button:hover{filter:brightness(1.1);}
  button.sec{background:#1c2536;color:#cbd5e1;}
  button.warn{background:#b45309;}
  button.off{background:#7f1d1d;}
  button.active-rf{outline:2px solid var(--ok);background:#065f46;color:#fff;}
  button:disabled{opacity:0.55;cursor:wait;}

  .alert-banner{background:rgba(248,113,113,.12);border:1px solid rgba(248,113,113,.4);color:#fca5a5;font-size:0.78rem;font-weight:600;padding:8px 10px;border-radius:8px;margin-bottom:10px;animation:alertPulse 2s ease-in-out infinite;}
  @keyframes alertPulse{0%,100%{opacity:1;}50%{opacity:.6;}}
  .url-row .v{display:flex;align-items:center;gap:6px;justify-content:flex-end;}
  .url-row a{color:var(--accent);text-decoration:none;}
  .copy-btn{flex:none;padding:3px 8px;font-size:0.7rem;background:#1c2536;color:#cbd5e1;border-radius:6px;}
  .pps-dot{display:inline-block;width:8px;height:8px;border-radius:50%;background:#334155;margin-right:6px;transition:background .1s;}
  .pps-dot.flash{background:#38bdf8;box-shadow:0 0 6px #38bdf8;}
  .sparkline{width:100%;display:block;background:#06090e;border:1px solid var(--border);border-radius:8px;margin-top:4px;}

  /* Osciloscópio AM */
  .scope-ctrls{display:flex;gap:6px;align-items:center;}
  .scope-btn{flex:none;padding:3px 9px;font-size:0.72rem;border-radius:6px;background:#1c2536;color:#cbd5e1;border:1px solid #2b384d;}
  .scope-btn.on{background:#0284c7;color:#fff;border-color:#38bdf8;}
  .scope-btn.hold{background:#b45309;color:#fff;border-color:#fbbf24;}
  .scope-box{position:relative;background:#05080c;border:1px solid #1e293b;border-radius:10px;overflow:hidden;box-shadow:inset 0 0 24px rgba(0,0,0,.78);}
  #scopeCanvas{display:block;width:100%;height:160px;}
  .scope-bar{display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;padding:7px 12px;background:#0a0f18;border-top:1px solid #1e293b;font-family:ui-monospace,monospace;font-size:0.73rem;color:#94a3b8;}
  .scope-bar strong{color:#38bdf8;}

  /* Matriz de 60 Bits do Quadro Atômico */
  .frame-meta{display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;margin-bottom:10px;font-size:0.79rem;}
  .frame-legend{display:flex;gap:12px;font-size:0.74rem;color:var(--muted);}
  .lg-item{display:inline-flex;align-items:center;gap:5px;}
  .sw{width:10px;height:10px;border-radius:3px;display:inline-block;}
  .sw-0{background:#1e293b;border:1px solid #334155;}
  .sw-1{background:#0284c7;}
  .sw-2{background:#d97706;}
  .bits-grid{display:grid;grid-template-columns:repeat(15,1fr);gap:4px;}
  @media(max-width:600px){.bits-grid{grid-template-columns:repeat(10,1fr);}}
  .bit-cell{background:#1e293b;border:1px solid #334155;border-radius:5px;padding:4px 2px;text-align:center;font-family:monospace;font-size:0.68rem;color:#94a3b8;transition:transform .1s,box-shadow .1s;}
  .bit-cell.b1{background:rgba(2,132,199,.35);border-color:#38bdf8;color:#e0f2fe;}
  .bit-cell.b2{background:rgba(217,119,6,.35);border-color:#fbbf24;color:#fef3c7;font-weight:700;}
  .bit-cell.cur{transform:scale(1.12);box-shadow:0 0 10px var(--ok);border-color:var(--ok);background:#065f46;color:#fff;font-weight:800;z-index:2;}
  .bit-val{display:block;font-size:0.72rem;font-weight:700;margin-top:1px;}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div class="brand">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="2"/><path d="M16.24 7.76a6 6 0 0 1 0 8.49m-8.48-.01a6 6 0 0 1 0-8.49m11.31-2.82a10 10 0 0 1 0 14.14m-14.14 0a10 10 0 0 1 0-14.14"/></svg>
      <div>
        <h1>Minitorre Atômica 60 kHz</h1>
        <div class="sub-h">Emissor Horário WWVB / JJY • ESP32 + L9110S + NEO-6M</div>
      </div>
    </div>
    <div class="status-pills">
      <span class="pill"><span class="led-dot" id="carrierLed"></span><span id="carrierTxt">RF STANDBY</span></span>
      <span class="pill" id="srcBadge">Carregando...</span>
    </div>
  </header>

  <div id="toast"></div>

  <div class="grid">
    <!-- CARD 1: TRANSMISSÃO RF 60 kHz -->
    <div class="card">
      <div class="card-hd">
        <h2><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M4.9 19.1C1 15.2 1 8.8 4.9 4.9"/><path d="M7.8 16.2c-2.3-2.3-2.3-6.1 0-8.5"/><circle cx="12" cy="12" r="2"/><path d="M16.2 7.8c2.3 2.3 2.3 6.1 0 8.5"/><path d="M19.1 4.9C23 8.8 23 15.1 19.1 19"/></svg>Estágio RF 60 kHz</h2>
        <span class="tag">Ponte H 180°</span>
      </div>
      <div class="kv"><span class="k">Protocolo Ativo</span><span class="v" id="rfModeLabel">--</span></div>
      <div class="kv"><span class="k">Redução de amplitude no bit</span><span class="v" id="ampReduction">--</span></div>
      <div class="kv"><span class="k">Janela de Emissão</span><span class="v" id="txState">--</span></div>
      <div class="prog-wrap"><div class="prog-bar" id="burstBar"></div></div>
      <div class="kv"><span class="k">Pulso Atual (GPIO 2)</span><span class="v" id="rfBit">--</span></div>
      <div class="btns">
        <button id="btnWwvb" onclick="setRf(1)">WWVB (Citizen MAO)</button>
        <button id="btnJjy" class="sec" onclick="setRf(2)">JJY (Japão +9)</button>
      </div>
      <div class="btns">
        <button id="btnCal" class="warn" onclick="setRf(3)">Calibrar (CW 100%)</button>
        <button id="btnOff" class="off" onclick="setRf(0)">Desligar RF</button>
      </div>
      <div class="btns">
        <button onclick="burst10()">Irradiar Agora (Burst 10 min)</button>
      </div>
      <div class="btns">
        <button id="btnPolSmart" class="sec" onclick="setPolicy(1)">Inteligente (02h/03h/04h)</button>
        <button id="btnPolCont" class="sec" onclick="setPolicy(0)">Contínuo (24h)</button>
      </div>
    </div>

    <!-- CARD 2: RELÓGIO E CASCATA -->
    <div class="card">
      <div class="card-hd">
        <h2><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="10"/><polyline points="12 6 12 12 16 14"/></svg>Base de Tempo & Cascata</h2>
        <span class="tag" id="tzBadge">UTC-04:00</span>
      </div>
      <div class="clock-hero">
        <div>
          <div class="clock-big" id="localTime">--:--:--</div>
          <div class="clock-date" id="localDate">--/--/----</div>
        </div>
        <div class="clock-sub">
          <div style="color:#cbd5e1;font-weight:600;">Referência Atômica</div>
          <div id="utcTime">--/--/---- --:--:-- UTC</div>
        </div>
      </div>
      <div id="holdoverAlert" class="alert-banner" style="display:none;">⚠ Em holdover interno há muito tempo — sem GPS/NTP real, o relógio pode estar derivando.</div>
      <div class="kv"><span class="k">Fonte Prioritária Ativa</span><span class="v" id="srcName">--</span></div>
      <div class="kv"><span class="k">Último Sincronismo</span><span class="v" id="lastSync">--</span></div>
      <div class="kv url-row"><span class="k">Acesso Local / AP</span><span class="v"><a href="http://minitorre.local" id="localUrl">http://minitorre.local</a> <button class="copy-btn" onclick="copyUrl()" title="Copiar endereço">copiar</button></span></div>
      <label class="k" for="tzSel" style="display:block;margin-top:8px;">Fuso Horário Local (Salvo na NVS):</label>
      <select id="tzSel" onchange="saveTz(this.value)"></select>
      <div class="btns">
        <button class="sec" onclick="syncBrowser()">Sincronizar Navegador</button>
        <button class="sec" onclick="forceNtp()">Consultar NTP</button>
      </div>
    </div>

    <!-- CARD 3: OSCILOSCÓPIO DE ENVOLTÓRIA AM (60 kHz) -->
    <div class="card full">
      <div class="card-hd">
        <h2><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><polyline points="22 12 18 12 15 21 9 3 6 12 2 12"/></svg>Osciloscópio de Envoltória AM (60 kHz)</h2>
        <div class="scope-ctrls">
          <button class="scope-btn" id="scZ4" onclick="setScopeZoom(4)">0,5s/div</button>
          <button class="scope-btn on" id="scZ8" onclick="setScopeZoom(8)">1,0s/div</button>
          <button class="scope-btn" id="scZ16" onclick="setScopeZoom(16)">2,0s/div</button>
          <button class="scope-btn" id="scHold" onclick="toggleScopeHold()">HOLD</button>
        </div>
      </div>
      <div class="scope-box">
        <canvas id="scopeCanvas"></canvas>
        <div class="scope-bar">
          <span>CH1 (GPIO 18/19): <strong id="scopeCh1">STANDBY</strong></span>
          <span>Pulso: <strong id="scopePulse">--</strong></span>
          <span>Portadora: <strong>60.000 Hz (~10 Vpp)</strong></span>
        </div>
      </div>
    </div>

    <!-- CARD 4: MATRIZ DE BITS DO QUADRO ATÔMICO (60s) -->
    <div class="card full">
      <div class="card-hd">
        <h2><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="3" y="3" width="18" height="18" rx="2"/><path d="M3 9h18M9 21V9"/></svg>Quadro Horário Codificado (60 Segundos)</h2>
        <span class="tag" id="frameSummary">--</span>
      </div>
      <div class="frame-meta">
        <span>Cada célula representa 1 segundo da portadora de 60 kHz modulada em amplitude (AM).</span>
        <div class="frame-legend">
          <span class="lg-item"><i class="sw sw-0"></i>Bit 0</span>
          <span class="lg-item"><i class="sw sw-1"></i>Bit 1</span>
          <span class="lg-item"><i class="sw sw-2"></i>Marcador (P/M)</span>
        </div>
      </div>
      <div class="bits-grid" id="bitsGrid"></div>
    </div>

    <!-- CARD 5: TELEMETRIA GPS -->
    <div class="card">
      <div class="card-hd">
        <h2><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><polygon points="3 11 22 2 13 21 11 13 3 11"/></svg>Receptor GPS (u-blox NEO-6M)</h2>
        <span class="tag" id="gpsFixBadge">--</span>
      </div>
      <div class="kv"><span class="k">Satélites / Precisão HDOP</span><span class="v" id="gpsSats">--</span></div>
      <div class="kv"><span class="k">Coordenadas (Lat / Lon)</span><span class="v" id="gpsPos">--</span></div>
      <div class="kv"><span class="k">Altitude / Velocidade</span><span class="v" id="gpsAltSpd">--</span></div>
      <div class="kv"><span class="k">Sentenças NMEA (OK / Err / Bytes)</span><span class="v" id="gpsFrames">--</span></div>
      <div class="kv"><span class="k">PPS (borda exata do segundo)</span><span class="v"><span class="pps-dot" id="ppsDot"></span><span id="ppsStatus">--</span></span></div>
      <div class="k" style="margin-top:8px;">Qualidade do GPS (últimos ~5min)</div>
      <canvas id="gpsSparkline" class="sparkline" height="44"></canvas>
      <pre class="nmea" id="nmeaRaw">$GPRMC...</pre>
    </div>

    <!-- CARD 6: WI-FI & SAÚDE DO HARDWARE -->
    <div class="card">
      <div class="card-hd">
        <h2><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M5 12.55a11 11 0 0 1 14.08 0"/><path d="M1.42 9a16 16 0 0 1 21.16 0"/><path d="M8.53 16.11a6 6 0 0 1 6.95 0"/><line x1="12" y1="20" x2="12.01" y2="20"/></svg>Rede Wi-Fi & Diagnóstico ESP32</h2>
        <span class="tag" id="uptimeTag">--</span>
      </div>
      <div class="kv"><span class="k">Roteador (STA)</span><span class="v" id="staInfo">--</span></div>
      <div class="kv"><span class="k">Ponto de Acesso (AP)</span><span class="v" id="apInfo">--</span></div>
      <div class="kv"><span class="k">Hardware (RAM / Temp / Reset)</span><span class="v" id="hwHealth">--</span></div>
      <div class="btns">
        <button class="sec" id="btnScan" onclick="scanWifi()">Buscar Redes Wi-Fi 2.4 GHz</button>
      </div>
      <select id="wifiList" onchange="document.getElementById('wifiSsid').value=this.value">
        <option value="">-- Clique em Buscar Redes ou digite abaixo --</option>
      </select>
      <input type="text" id="wifiSsid" placeholder="Nome da Rede (SSID)">
      <input type="password" id="wifiPass" placeholder="Senha do Wi-Fi (vazio se aberta)">
      <div class="btns">
        <button onclick="connectWifi()">Conectar e Salvar na Flash</button>
      </div>
      <div class="btns">
        <button class="sec" onclick="downloadDiag()">Baixar Diagnóstico (.json)</button>
        <button class="warn" onclick="restartDevice()">Reiniciar ESP32</button>
      </div>
    </div>
  </div>
</div>

<script>
const tzZones = [
  [-600, "UTC-10:00 — Honolulu"],
  [-540, "UTC-09:00 — Anchorage, Juneau, Nome, Sitka"],
  [-480, "UTC-08:00 — Los Angeles, Vancouver, Tijuana, Whitehorse"],
  [-420, "UTC-07:00 — Denver, Phoenix, Edmonton, Boise, Chihuahua, Hermosillo"],
  [-360, "UTC-06:00 — Chicago, Cidade do México, Monterrey, Winnipeg, Guatemala, Manágua, Tegucigalpa"],
  [-300, "UTC-05:00 — Nova Iorque, Detroit, Indianápolis, Toronto, Bogotá, Lima, Panamá, Havana, Rio Branco, Eirunepé"],
  [-240, "UTC-04:00 — Campo Grande, Cuiabá, Manaus, Boa Vista, Porto Velho, La Paz, Caracas, Santo Domingo, Halifax"],
  [-180, "UTC-03:00 — Brasília, São Paulo, Recife, Belém, Fortaleza, Buenos Aires, Santiago, Montevidéu, Assunção"],
  [0,    "UTC+00:00 — Londres, Lisboa, Dublin, Casablanca, Acra, Dacar, Reiquiavique"],
  [60,   "UTC+01:00 — Berlim, Paris, Madrid, Roma, Zurique, Bruxelas, Amesterdão, Viena, Praga, Varsóvia, Luanda, Lagos"],
  [120,  "UTC+02:00 — Atenas, Cairo, Jerusalém, Joanesburgo, Helsínquia, Bucareste, Sófia, Kiev / Uzhhorod, Trípoli"],
  [180,  "UTC+03:00 — Moscou, Istambul, Riade, Bagdá, Nairóbi, Adis Abeba, Kuwait, Doha / Amã, Minsk"],
  [210,  "UTC+03:30 — Teerã"],
  [240,  "UTC+04:00 — Dubai, Bacu, Mascate, Tiblíssi, Yerevan, Samara"],
  [270,  "UTC+04:30 — Cabul"],
  [300,  "UTC+05:00 — Carachi, Tashkent, Samarcanda, Yekaterinburg, Dushanbe, Asgabate"],
  [330,  "UTC+05:30 — Calcutá, Colombo"],
  [345,  "UTC+05:45 — Catmandu"],
  [360,  "UTC+06:00 — Daca, Almaty, Bisqueque, Omsk, Thimbu"],
  [390,  "UTC+06:30 — Rangum"],
  [420,  "UTC+07:00 — Bancoque, Jacarta, Pontianak, Pnom Pene, Vienciana, Novosibirsk, Krasnoyarsk"],
  [480,  "UTC+08:00 — Xangai, Taipé, Manila, Kuala Lumpur, Perth, Macassar, Irkutsk, Urumqi"],
  [540,  "UTC+09:00 — Tóquio, Seul, Pionguiangue, Díli, Yakutsk, Jayapura"],
  [570,  "UTC+09:30 — Darwin"],
  [600,  "UTC+10:00 — Brisbane, Vladivostok, Port Moresby"],
  [630,  "UTC+10:30 — Adelaide, Broken Hill"],
  [660,  "UTC+11:00 — Sydney, Melbourne, Hobart, Nouméa, Magadan"],
  [720,  "UTC+12:00 — Anadyr"],
  [780,  "UTC+13:00 — Auckland, Estação McMurdo"]
];

let scopeState = { rfMode: 0, txAllowed: false, frameBits: '', curSec: 0, syncPerf: 0, zoomSec: 8, hold: false, frozenTotalMs: 0 };
let lastPpsCount = null;
let lastStatus = null;
const GPS_HISTORY_MAX = 300; // ~5min a 1 amostra/s
let gpsHistory = []; // { hdop: number|null, sats: number }

function pushGpsSample(hdop, sats){
  gpsHistory.push({hdop, sats});
  if(gpsHistory.length > GPS_HISTORY_MAX) gpsHistory.shift();
  drawGpsSparkline();
}

function drawGpsSparkline(){
  const canvas = document.getElementById('gpsSparkline');
  if(!canvas) return;
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth, h = canvas.clientHeight;
  if(canvas.width !== Math.floor(w*dpr) || canvas.height !== Math.floor(h*dpr)){
    canvas.width = Math.floor(w*dpr); canvas.height = Math.floor(h*dpr);
  }
  const ctx = canvas.getContext('2d');
  ctx.save(); ctx.scale(dpr, dpr);
  ctx.clearRect(0,0,w,h);
  if(gpsHistory.length < 2){ ctx.restore(); return; }

  // Satélites (0-16+) como barras de fundo, HDOP (menor é melhor) como linha.
  const maxSats = 16;
  const n = gpsHistory.length;
  const stepX = w / Math.max(n-1, 1);
  ctx.fillStyle = 'rgba(56,189,248,0.18)';
  gpsHistory.forEach((s,i)=>{
    const barH = Math.min(s.sats / maxSats, 1) * h;
    ctx.fillRect(i*stepX, h-barH, Math.max(stepX,1), barH);
  });

  const hdopVals = gpsHistory.map(s=>s.hdop).filter(v=>v!==null && isFinite(v));
  if(hdopVals.length > 1){
    const maxHdop = Math.max(5, Math.max(...hdopVals));
    ctx.strokeStyle = '#fbbf24'; ctx.lineWidth = 1.5; ctx.beginPath();
    let started = false;
    gpsHistory.forEach((s,i)=>{
      if(s.hdop === null || !isFinite(s.hdop)) return;
      const y = h - (Math.min(s.hdop, maxHdop) / maxHdop) * h;
      if(!started){ ctx.moveTo(i*stepX, y); started = true; } else { ctx.lineTo(i*stepX, y); }
    });
    ctx.stroke();
  }
  ctx.restore();
}

function copyUrl(){
  const url = 'http://minitorre.local';
  if(navigator.clipboard && navigator.clipboard.writeText){
    navigator.clipboard.writeText(url).then(()=>showMsg('Endereço copiado!'));
  } else {
    showMsg('Não foi possível copiar automaticamente — selecione o endereço manualmente.');
  }
}

function restartDevice(){
  if(!confirm('Reiniciar o ESP32 agora? A transmissão RF para por alguns segundos durante o boot.')) return;
  fetch('/api/restart').then(r=>r.text()).then(t=>showMsg(t));
}

function downloadDiag(){
  if(!lastStatus){ showMsg('Aguarde o primeiro status carregar.'); return; }
  const payload = { capturadoEm: new Date().toISOString(), status: lastStatus, gpsHistorico: gpsHistory };
  const blob = new Blob([JSON.stringify(payload, null, 2)], {type:'application/json'});
  const a = document.createElement('a');
  a.href = URL.createObjectURL(blob);
  a.download = 'minitorre-diagnostico-' + Date.now() + '.json';
  document.body.appendChild(a);
  a.click();
  document.body.removeChild(a);
  URL.revokeObjectURL(a.href);
}
let scanTries = 0;

function setScopeZoom(sec){
  scopeState.zoomSec = sec;
  ['scZ4','scZ8','scZ16'].forEach(id=>document.getElementById(id).classList.remove('on'));
  document.getElementById('scZ'+sec).classList.add('on');
}

function toggleScopeHold(){
  scopeState.hold = !scopeState.hold;
  const btn = document.getElementById('scHold');
  btn.classList.toggle('hold', scopeState.hold);
  btn.innerText = scopeState.hold ? 'PAUSADO' : 'HOLD';
  if(scopeState.hold){
    scopeState.frozenTotalMs = (scopeState.curSec * 1000) + (performance.now() - scopeState.syncPerf);
  }
}

function initBitsGrid(){
  const g = document.getElementById('bitsGrid');
  let html = '';
  for(let i=0;i<60;i++){
    const s = i < 10 ? '0'+i : ''+i;
    html += '<div class="bit-cell" id="bc'+i+'">'+s+'<span class="bit-val" id="bv'+i+'">-</span></div>';
  }
  g.innerHTML = html;
}

function buildTzSelect(currentMins){
  const sel = document.getElementById('tzSel');
  if(sel.options.length === 0){
    tzZones.forEach(([m, label]) => {
      const opt = document.createElement('option');
      opt.value = m;
      opt.textContent = label;
      sel.appendChild(opt);
    });
  }
  if(document.activeElement !== sel){
    sel.value = currentMins;
  }
}

function showMsg(t){ document.getElementById('toast').innerText = t; }

function scanWifi(){
  const btn = document.getElementById('btnScan');
  btn.disabled = true;
  btn.innerText = 'Escaneando canais...';
  scanTries = 0;
  showMsg('Buscando redes 2.4 GHz (filtrando melhor sinal)...');
  pollScan();
}

function pollScan(){
  scanTries++;
  fetch('/api/wifi-scan').then(r=>r.json()).then(d=>{
    if(d.status === 'scanning'){
      if(scanTries < 18){
        setTimeout(pollScan, 600);
      } else {
        const btn = document.getElementById('btnScan');
        btn.disabled = false;
        btn.innerText = 'Buscar Redes Wi-Fi 2.4 GHz';
        showMsg('Tempo esgotado na varredura. Tente clicar novamente.');
      }
      return;
    }
    const btn = document.getElementById('btnScan');
    btn.disabled = false;
    btn.innerText = 'Buscar Redes Wi-Fi 2.4 GHz';
    const sel = document.getElementById('wifiList');
    sel.innerHTML = '<option value="">-- Selecione uma rede (' + d.networks.length + ' únicas) --</option>';
    d.networks.forEach(n => {
      const opt = document.createElement('option');
      opt.value = n.ssid;
      opt.textContent = n.ssid + ' (' + n.rssi + ' dBm)' + (n.open ? ' [Aberta]' : ' [Senha]');
      sel.appendChild(opt);
    });
    showMsg('Varredura concluída: ' + d.networks.length + ' redes encontradas.');
  }).catch(()=>{
    document.getElementById('btnScan').disabled = false;
    document.getElementById('btnScan').innerText = 'Buscar Redes Wi-Fi 2.4 GHz';
    showMsg('Falha de comunicação durante a busca.');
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

function evalCarrierAt(secIdx, msInSec){
  if(scopeState.rfMode === 0 || !scopeState.txAllowed) return false;
  if(scopeState.rfMode === 3) return true;
  if(!scopeState.frameBits || scopeState.frameBits.length !== 60) return false;
  const s = ((secIdx % 60) + 60) % 60;
  const sym = scopeState.frameBits[s];
  if(scopeState.rfMode === 1){
    const offMs = (sym === '0') ? 200 : ((sym === '1') ? 500 : 800);
    return msInSec >= offMs;
  } else {
    const onMs = (sym === '0') ? 800 : ((sym === '1') ? 500 : 200);
    return msInSec < onMs;
  }
}

function drawScope(){
  if(document.hidden){
    requestAnimationFrame(drawScope);
    return;
  }
  const canvas = document.getElementById('scopeCanvas');
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth;
  const h = canvas.clientHeight;
  if(canvas.width !== Math.floor(w * dpr) || canvas.height !== Math.floor(h * dpr)){
    canvas.width = Math.floor(w * dpr);
    canvas.height = Math.floor(h * dpr);
  }
  const ctx = canvas.getContext('2d');
  ctx.save();
  ctx.scale(dpr, dpr);

  ctx.fillStyle = '#05080c';
  ctx.fillRect(0, 0, w, h);

  const divsX = 8;
  const divsY = 4;
  ctx.strokeStyle = '#121b2a';
  ctx.lineWidth = 1;
  for(let i=1;i<divsX;i++){
    const x = (w / divsX) * i;
    ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, h); ctx.stroke();
  }
  for(let j=1;j<divsY;j++){
    const y = (h / divsY) * j;
    ctx.beginPath(); ctx.moveTo(0, y); ctx.lineTo(w, y); ctx.stroke();
  }

  const totalMsNow = scopeState.hold
    ? scopeState.frozenTotalMs
    : ((scopeState.curSec * 1000) + (performance.now() - scopeState.syncPerf));
  const windowMs = scopeState.zoomSec * 1000;

  const yHigh = 24;
  const yLow  = h - 24;
  const yMid  = (yHigh + yLow) / 2;

  ctx.fillStyle = '#475569';
  ctx.font = '10px monospace';
  ctx.fillText('+5Vpp (ON)', 8, yHigh - 6);
  ctx.fillText('AMPL. REDUZIDA', 8, yLow + 14);

  ctx.fillStyle = 'rgba(56, 189, 248, 0.14)';
  for(let px = 0; px < w; px += 2){
    const tSample = totalMsNow - ((w - px) / w) * windowMs;
    const secIdx = Math.floor(tSample / 1000);
    const msInSec = ((tSample % 1000) + 1000) % 1000;
    if(evalCarrierAt(secIdx, msInSec)){
      ctx.fillRect(px, yHigh, 2, yLow - yHigh);
      if((px % 4) === 0){
        ctx.fillStyle = 'rgba(56, 189, 248, 0.45)';
        ctx.fillRect(px, yHigh + 3, 1, yLow - yHigh - 6);
        ctx.fillStyle = 'rgba(56, 189, 248, 0.14)';
      }
    }
  }

  ctx.strokeStyle = '#38bdf8';
  ctx.lineWidth = 2.2;
  ctx.shadowColor = '#38bdf8';
  ctx.shadowBlur = 6;
  ctx.beginPath();
  let prevState = null;
  for(let px = 0; px <= w; px += 2){
    const tSample = totalMsNow - ((w - px) / w) * windowMs;
    const secIdx = Math.floor(tSample / 1000);
    const msInSec = ((tSample % 1000) + 1000) % 1000;
    const on = evalCarrierAt(secIdx, msInSec);
    const y = on ? yHigh : yLow;
    if(px === 0){
      ctx.moveTo(px, y);
    } else {
      if(on !== prevState) ctx.lineTo(px, prevState ? yHigh : yLow);
      ctx.lineTo(px, y);
    }
    prevState = on;
  }
  ctx.stroke();
  ctx.shadowBlur = 0;

  const firstSec = Math.floor((totalMsNow - windowMs) / 1000);
  const lastSec  = Math.floor(totalMsNow / 1000);
  ctx.font = '10px monospace';
  for(let s = firstSec + 1; s <= lastSec; s++){
    const tBorder = s * 1000;
    const px = w - ((totalMsNow - tBorder) / windowMs) * w;
    ctx.strokeStyle = 'rgba(148, 163, 184, 0.25)';
    ctx.setLineDash([3, 3]);
    ctx.beginPath(); ctx.moveTo(px, 0); ctx.lineTo(px, h); ctx.stroke();
    ctx.setLineDash([]);
    const sMod = ((s % 60) + 60) % 60;
    ctx.fillStyle = '#94a3b8';
    ctx.fillText('S' + (sMod < 10 ? '0'+sMod : sMod), px + 3, yMid - 4);
  }

  const liveTotalMs = (scopeState.curSec * 1000) + (performance.now() - scopeState.syncPerf);
  const liveSecMod = ((Math.floor(liveTotalMs / 1000) % 60) + 60) % 60;
  const nowOn = evalCarrierAt(Math.floor(liveTotalMs / 1000), ((liveTotalMs % 1000) + 1000) % 1000);

  const led = document.getElementById('carrierLed');
  const cTxt = document.getElementById('carrierTxt');
  const ch1 = document.getElementById('scopeCh1');
  if(nowOn){
    led.classList.add('on');
    cTxt.innerText = '60 kHz ATIVO';
    ch1.innerText = 'PORTADORA ON';
    ch1.style.color = '#34d399';
  } else {
    led.classList.remove('on');
    cTxt.innerText = (scopeState.rfMode === 0 || !scopeState.txAllowed) ? 'RF STANDBY' : 'AMPLITUDE REDUZIDA';
    ch1.innerText = (scopeState.rfMode === 0 || !scopeState.txAllowed) ? 'STANDBY' : 'REDUZIDA (LOW)';
    ch1.style.color = '#fbbf24';
  }

  if(scopeState.frameBits && scopeState.frameBits.length === 60){
    const prevCur = document.querySelector('.bit-cell.cur');
    const targetCur = document.getElementById('bc' + liveSecMod);
    if(targetCur && prevCur !== targetCur){
      if(prevCur) prevCur.classList.remove('cur');
      targetCur.classList.add('cur');
    }
  }

  ctx.restore();
  requestAnimationFrame(drawScope);
}

function qualityBadge(val, goodCond, midCond, label){
  const cls = goodCond ? 'q-good' : (midCond ? 'q-mid' : 'q-bad');
  return '<span class="badge-inline ' + cls + '">' + label + '</span>';
}

function fetchStatus(){
  fetch('/api/status').then(r=>r.json()).then(d=>{
    scopeState.rfMode = d.rfMode;
    scopeState.txAllowed = d.txAllowed;
    scopeState.frameBits = d.frameBits || '';
    scopeState.curSec = d.curSec || 0;
    scopeState.syncPerf = performance.now();

    document.getElementById('srcBadge').innerText = d.srcShort;
    document.getElementById('rfModeLabel').innerText = d.rfModeLabel;
    document.getElementById('txState').innerText = d.txState;
    document.getElementById('burstBar').style.width = d.burstPct + '%';
    document.getElementById('rfBit').innerText = d.rfBit;
    document.getElementById('scopePulse').innerText = d.rfBit;

    ['btnOff','btnWwvb','btnJjy','btnCal'].forEach(id=>document.getElementById(id).classList.remove('active-rf'));
    if(d.rfMode===0) document.getElementById('btnOff').classList.add('active-rf');
    if(d.rfMode===1) document.getElementById('btnWwvb').classList.add('active-rf');
    if(d.rfMode===2) document.getElementById('btnJjy').classList.add('active-rf');
    if(d.rfMode===3) document.getElementById('btnCal').classList.add('active-rf');

    document.getElementById('btnPolSmart').classList.toggle('active-rf', d.txPolicy===1);
    document.getElementById('btnPolCont').classList.toggle('active-rf', d.txPolicy===0);

    document.getElementById('localTime').innerText = d.localTime;
    document.getElementById('localDate').innerText = d.localDate;
    document.getElementById('utcTime').innerText = d.utcTime;
    document.getElementById('srcName').innerText = d.srcName;
    document.getElementById('lastSync').innerText = d.lastSync;
    document.getElementById('tzBadge').innerText = d.tzLabel;

    const ampEl = document.getElementById('ampReduction');
    if(d.rfMode === 1) ampEl.innerText = '~-17 dB (≈1/7 da amplitude, NIST)';
    else if(d.rfMode === 2) ampEl.innerText = '~-20 dB (≈1/10 da amplitude, NICT)';
    else ampEl.innerText = '--';

    document.getElementById('holdoverAlert').style.display =
      (d.isHoldover && d.syncAgeSec > 3600) ? 'block' : 'none';

    const ppsDot = document.getElementById('ppsDot');
    if(typeof lastPpsCount === 'number' && d.ppsCount !== lastPpsCount){
      ppsDot.classList.add('flash');
      setTimeout(()=>ppsDot.classList.remove('flash'), 150);
    }
    lastPpsCount = d.ppsCount;

    pushGpsSample(d.gpsFix ? parseFloat(d.gpsHdop) : null, d.gpsSats);
    lastStatus = d; // guarda pro botão de baixar diagnóstico

    document.getElementById('frameSummary').innerText = d.frameSummary;
    if(d.frameBits && d.frameBits.length === 60){
      for(let i=0;i<60;i++){
        const ch = d.frameBits[i];
        const cell = document.getElementById('bc'+i);
        const val = document.getElementById('bv'+i);
        cell.className = 'bit-cell' + (ch==='1' ? ' b1' : (ch==='2' ? ' b2' : '')) + (i===d.curSec ? ' cur' : '');
        val.innerText = (ch==='2') ? 'P' : ch;
      }
    }

    const fixB = document.getElementById('gpsFixBadge');
    fixB.innerText = d.gpsFix ? 'FIX TRAVADO (A)' : 'BUSCANDO (V)';
    fixB.style.color = d.gpsFix ? '#34d399' : '#fbbf24';
    const hdopNum = parseFloat(d.gpsHdop);
    const hdopTag = (d.gpsFix && hdopNum <= 2.5) ? qualityBadge(hdopNum, true, false, 'Ótimo')
                  : (d.gpsFix && hdopNum <= 5.0) ? qualityBadge(hdopNum, false, true, 'Médio')
                  : qualityBadge(hdopNum, false, false, 'Fraco');
    document.getElementById('gpsSats').innerHTML = d.gpsSats + ' sats | HDOP ' + d.gpsHdop + hdopTag;
    document.getElementById('gpsPos').innerText = d.gpsPos;
    document.getElementById('gpsAltSpd').innerText = d.gpsAlt + ' m | ' + d.gpsSpd + ' km/h';
    document.getElementById('gpsFrames').innerText = d.gpsOk + ' OK / ' + d.gpsErr + ' err (' + d.gpsBytes + ' B)';
    const ppsEl = document.getElementById('ppsStatus');
    ppsEl.innerText = d.ppsLocked ? 'TRAVADO (µs)' : 'AUSENTE (usando NMEA)';
    ppsEl.style.color = d.ppsLocked ? '#34d399' : '#94a3b8';
    document.getElementById('nmeaRaw').innerText = d.nmeaRaw;

    const rssiNum = parseInt(d.rssi);
    const rssiTag = !isNaN(rssiNum)
      ? qualityBadge(rssiNum, rssiNum >= -65, rssiNum >= -78, rssiNum >= -65 ? 'Forte' : (rssiNum >= -78 ? 'Bom' : 'Fraco'))
      : '';
    document.getElementById('staInfo').innerHTML = d.staInfo + ' (' + d.rssi + ')' + rssiTag;
    document.getElementById('apInfo').innerText = d.apInfo;
    document.getElementById('uptimeTag').innerText = 'Up: ' + d.uptime;
    document.getElementById('hwHealth').innerText = d.heapFree + ' KB livres | ' + d.tempC + ' °C | ' + d.rstReason;

    const ssidInput = document.getElementById('wifiSsid');
    if(!ssidInput.value && d.savedSsid) ssidInput.value = d.savedSsid;

    buildTzSelect(d.tzOffset);
  }).catch(()=>{ document.getElementById('srcBadge').innerText = 'Reconectando...'; });
}

initBitsGrid();
requestAnimationFrame(drawScope);
fetchStatus();
setInterval(fetchStatus, 1000);
</script>
</body>
</html>
)rawliteral";

// ================= ROTAS DA PÁGINA E API JSON ============
void handleRoot() {
  server.sendHeader("Cache-Control", "no-cache");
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
    // Libera o rádio da tentativa de reconexão STA sem bloquear o loop() —
    // isso corromperia o timing de bit (200/500/800ms) da portadora WWVB/JJY.
    // scanNetworks(true) roda em background e não precisa do disconnect concluído.
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.disconnect(false);
    }
    WiFi.scanDelete();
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

  // Deduplica SSIDs repetidos mantendo o AP com maior RSSI (melhor sinal)
  struct NetItem {
    String ssid;
    int32_t rssi;
    bool open;
  };
  const int MAX_UNIQUE = 32;
  NetItem uniqueNets[MAX_UNIQUE];
  int uniqueCount = 0;

  for (int i = 0; i < n; i++) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;
    int32_t rssi = WiFi.RSSI(i);
    bool isOpen = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);

    int existingIdx = -1;
    for (int j = 0; j < uniqueCount; j++) {
      if (uniqueNets[j].ssid == ssid) {
        existingIdx = j;
        break;
      }
    }

    if (existingIdx >= 0) {
      if (rssi > uniqueNets[existingIdx].rssi) {
        uniqueNets[existingIdx].rssi = rssi;
        uniqueNets[existingIdx].open = isOpen;
      }
    } else if (uniqueCount < MAX_UNIQUE) {
      uniqueNets[uniqueCount].ssid = ssid;
      uniqueNets[uniqueCount].rssi = rssi;
      uniqueNets[uniqueCount].open = isOpen;
      uniqueCount++;
    }
  }

  // Ordena do melhor sinal (maior RSSI) para o mais fraco
  for (int i = 0; i < uniqueCount - 1; i++) {
    for (int j = i + 1; j < uniqueCount; j++) {
      if (uniqueNets[j].rssi > uniqueNets[i].rssi) {
        NetItem tmp = uniqueNets[i];
        uniqueNets[i] = uniqueNets[j];
        uniqueNets[j] = tmp;
      }
    }
  }

  String json = "{\"status\":\"done\",\"networks\":[";
  for (int i = 0; i < uniqueCount; i++) {
    if (i > 0) json += ",";
    json += "{\"ssid\":\"" + escapeJson(uniqueNets[i].ssid) + "\",";
    json += "\"rssi\":" + String(uniqueNets[i].rssi) + ",";
    json += "\"open\":" + String(uniqueNets[i].open ? "true" : "false") + "}";
  }
  json += "]}";
  WiFi.scanDelete();

  // Retoma tentativa de conexão caso houvesse rede salva desconectada
  if (savedSsid.length() > 0 && WiFi.status() != WL_CONNECTED) {
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  }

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

  char bufUtc[36], bufLocalTime[16], bufLocalDate[24];
  strftime(bufUtc, sizeof(bufUtc), "%d/%m/%Y %H:%M:%S UTC", &utcInfo);
  strftime(bufLocalTime, sizeof(bufLocalTime), "%H:%M:%S", &localInfo);
  strftime(bufLocalDate, sizeof(bufLocalDate), "%d/%m/%Y", &localInfo);

  unsigned long nowMs = millis();
  unsigned long upSec = nowMs / 1000;
  char upBuf[24];
  snprintf(upBuf, sizeof(upBuf), "%luh %02lum %02lus", upSec / 3600, (upSec % 3600) / 60, upSec % 60);

  char syncAgeBuf[24];
  if (lastAnySyncMillis == 0) strcpy(syncAgeBuf, "Nunca");
  else snprintf(syncAgeBuf, sizeof(syncAgeBuf), "há %lus", (nowMs - lastAnySyncMillis) / 1000);

  int burstPct = 0;
  if (rfMode == RF_CAL && calEndMillis > nowMs) {
    burstPct = (int)(((calEndMillis - nowMs) * 100UL) / CAL_MAX_MS);
  } else if (rfMode != RF_OFF && txPolicy == TX_CONTINUOUS && synced) {
    burstPct = 100;
  } else if (txPolicy == TX_SMART && burstEndMillis > nowMs) {
    burstPct = (int)(((burstEndMillis - nowMs) * 100UL) / BURST_DUR_MS);
  }
  if (burstPct > 100) burstPct = 100;
  if (burstPct < 0) burstPct = 0;

  char bitsStr[61];
  for (int i = 0; i < 60; i++) {
    bitsStr[i] = (char)('0' + currentFrame[i]);
  }
  bitsStr[60] = '\0';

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

  unsigned long syncAgeSec = (lastAnySyncMillis == 0) ? 0 : ((nowMs - lastAnySyncMillis) / 1000);

  char json[1800];
  snprintf(json, sizeof(json),
    "{\"srcShort\":\"%s\",\"srcName\":\"%s\",\"utcTime\":\"%s\",\"localTime\":\"%s\",\"localDate\":\"%s\","
    "\"lastSync\":\"%s\",\"syncAgeSec\":%lu,\"isHoldover\":%s,\"tzLabel\":\"%s\",\"tzOffset\":%d,"
    "\"carrierOn\":%s,\"txAllowed\":%s,\"rfMode\":%d,\"rfModeLabel\":\"%s\",\"txPolicy\":%d,\"txState\":\"%s\",\"burstPct\":%d,\"rfBit\":\"%s\","
    "\"frameSummary\":\"%s\",\"frameBits\":\"%s\",\"curSec\":%d,"
    "\"ppsLocked\":%s,\"ppsCount\":%lu,"
    "\"gpsFix\":%s,\"gpsSats\":%d,\"gpsHdop\":\"%.1f\",\"gpsPos\":\"%s / %s\",\"gpsAlt\":\"%.0f\",\"gpsSpd\":\"%.1f\","
    "\"gpsOk\":%lu,\"gpsErr\":%lu,\"gpsBytes\":%lu,\"nmeaRaw\":\"%s\","
    "\"staInfo\":\"%s\",\"rssi\":\"%s\",\"apInfo\":\"%s\",\"savedSsid\":\"%s\",\"uptime\":\"%s\","
    "\"heapFree\":%u,\"tempC\":\"%.1f\",\"rstReason\":\"%s\"}",
    srcShort,
    getSourceName(currentSource),
    synced ? bufUtc : "Aguardando sincronismo...",
    synced ? bufLocalTime : "--:--:--",
    synced ? bufLocalDate : "--/--/----",
    syncAgeBuf,
    syncAgeSec,
    (currentSource == SRC_ESP_HOLDOVER) ? "true" : "false",
    formatUtcOffset(tzOffsetMinutes).c_str(),
    tzOffsetMinutes,
    (carrierDutyNow == CARRIER_DUTY_FULL) ? "true" : "false",
    windowPermittedNow ? "true" : "false",
    (int)rfMode,
    getRfModeName(rfMode),
    (int)txPolicy,
    txStateLabel,
    burstPct,
    currentBitLabel,
    frameSummary,
    bitsStr,
    currentSecond,
    isPpsFresh() ? "true" : "false",
    (unsigned long)ppsPulseCount,
    gpsFixValid ? "true" : "false",
    gpsSatellites,
    gpsHdop,
    gpsLat, gpsLon,
    gpsAltM, gpsSpeedKmh,
    gpsValidSentences,
    gpsBadChecksums,
    gpsBytesRead,
    cleanNmea.c_str(),
    escapeJson(staInfo).c_str(),
    rssiStr.c_str(),
    apInfo.c_str(),
    escapeJson(savedSsid).c_str(),
    upBuf,
    ESP.getFreeHeap() / 1024,
    temperatureRead(),
    getResetReasonStr()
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
      triggerBurst10Min();
    } else if (rfMode == RF_CAL) {
      calEndMillis = millis() + CAL_MAX_MS;
    }
    prefs.begin("minitorre", false);
    prefs.putInt("rf_mode", (m == RF_CAL) ? (int)RF_WWVB : m);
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
  if (rfMode == RF_OFF || rfMode == RF_CAL) rfMode = RF_WWVB;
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

bool restartRequested = false;
unsigned long restartAtMillis = 0;

void handleRestart() {
  server.send(200, "text/plain", "Reiniciando em 1s...");
  // Agenda o reboot para depois que a resposta HTTP sair (nao bloqueia o
  // loop() aqui, so' marca a intencao -- o reboot de fato acontece no loop()).
  restartRequested = true;
  restartAtMillis  = millis() + 1000;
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

  // Ativa Hardware Watchdog de 6 segundos para recuperação automática
  esp_task_wdt_config_t wdt_cfg = {
    .timeout_ms = 6000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  if (esp_task_wdt_init(&wdt_cfg) != ESP_OK) {
    Serial.println("# AVISO: esp_task_wdt_init falhou (timeout/panic configurado pode nao estar em vigor).");
  }
  esp_task_wdt_add(NULL);

  gpsSerial.begin(9600, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
  setupCarrier60kHz();

  // PPS é opcional: com INPUT_PULLDOWN, se não houver fio nenhum ligado em
  // GPS_PPS_PIN o pino fica preso em LOW (em vez de flutuando e disparando
  // interrupções falsas por ruído) -- isPpsFresh() nunca fica true e o
  // firmware usa normalmente o tv_usec do gettimeofday, como antes. O
  // pull-down fraco (~45kΩ) não atrapalha o pulso real do GPS quando ligado.
  pinMode(GPS_PPS_PIN, INPUT_PULLDOWN);
  attachInterrupt(digitalPinToInterrupt(GPS_PPS_PIN), onPpsRising, RISING);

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
  WiFi.setAutoReconnect(true);
  delay(100);
  WiFi.softAP(AP_SSID, AP_PASS);
  if (savedSsid.length() > 0) {
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  }

  Serial.println("\n=== MINITORRE ATOMICA 60 kHz (VERSAO HARDENED) ===");
  Serial.print("IP AP Direto: http://");
  Serial.println(WiFi.softAPIP());

  unsigned long startAttempt = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startAttempt < 8000) {
    esp_task_wdt_reset();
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
  server.on("/api/restart", handleRestart);
  server.begin();
}

void loop() {
  esp_task_wdt_reset();

  unsigned long nowMs = millis();

  if (restartRequested && nowMs >= restartAtMillis) {
    ESP.restart();
  }

  // Após 10 segundos ligado normalmente, zera o contador de religamentos rápidos
  if (!bootCountCleared && nowMs > 10000) {
    bootCountCleared = true;
    prefs.begin("minitorre", false);
    prefs.putInt("boot_cnt", 0);
    prefs.end();
  }

  // Reconexão Wi-Fi não-bloqueante a cada 30s (somente se não houver scan em andamento)
  if (!wifiScanRunning && savedSsid.length() > 0 && WiFi.status() != WL_CONNECTED && (nowMs - lastWifiReconnectAttempt > 30000)) {
    lastWifiReconnectAttempt = nowMs;
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  }

  updateTimeCascade();
  updateRfModulation();
  server.handleClient();
}