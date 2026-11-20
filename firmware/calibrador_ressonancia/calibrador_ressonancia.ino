#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include "driver/ledc.h"

// ================= CONFIGURAÇÕES DE REDE =================
const char* DEFAULT_WIFI_SSID = "";
const char* DEFAULT_WIFI_PASS = "";

String savedSsid = "";
String savedPass = "";

const char* AP_SSID   = "Calibrador-60kHz";
const char* AP_PASS   = "1357902468";
const char* MDNS_HOST = "calibrador"; // Acesso via http://calibrador.local

// ================= PINOS DE HARDWARE =====================
static const int ADC_ENVELOPE_PIN = 34; // Detector de envoltória (ADC1_CH6, apenas entrada)
static const int LED_METER_PIN    = 2;  // LED azul onboard (brilho proporcional ao campo RF)

// ================= PARÂMETROS DO MEDIDOR =================
static const int SAMPLES_PER_READ             = 64;    // Oversampling para reduzir ruído do ADC
static const unsigned long SERIAL_INTERVAL_MS = 80;    // Taxa de atualização do Serial Plotter
static const float EMA_ALPHA                  = 0.25f; // Suavização exponencial da leitura

uint16_t baselineOffset = 0;
uint16_t lastRawNet     = 0;
uint16_t peakHold       = 0;
float emaValue          = 0.0f;
unsigned long lastSerialMillis = 0;

// ================= SERVIDOR WEB E MEMÓRIA NVS ============
WebServer server(80);
Preferences prefs;

bool wifiScanRunning = false;
bool bootCountCleared = false;
unsigned long lastWifiReconnectAttempt = 0;

// ================= TARA NÃO-BLOQUEANTE ====================
static const int TARE_SAMPLES = 16;
static const unsigned long TARE_SAMPLE_INTERVAL_MS = 5;
bool tareInProgress = false;
int tareSampleCount = 0;
uint32_t tareSampleSum = 0;
unsigned long tareLastSampleMs = 0;

// ================= PWM DO LED MEDIDOR (LEDC) =============
void setupLedMeter() {
  ledc_timer_config_t timer_conf = {};
  timer_conf.speed_mode      = LEDC_HIGH_SPEED_MODE;
  timer_conf.duty_resolution = LEDC_TIMER_8_BIT;
  timer_conf.timer_num       = LEDC_TIMER_0;
  timer_conf.freq_hz         = 5000;
  timer_conf.clk_cfg         = LEDC_AUTO_CLK;
  ledc_timer_config(&timer_conf);

  ledc_channel_config_t ch = {};
  ch.gpio_num   = LED_METER_PIN;
  ch.speed_mode = LEDC_HIGH_SPEED_MODE;
  ch.channel    = LEDC_CHANNEL_0;
  ch.intr_type  = LEDC_INTR_DISABLE;
  ch.timer_sel  = LEDC_TIMER_0;
  ch.duty       = 0;
  ch.hpoint     = 0;
  ledc_channel_config(&ch);
}

inline void setLedMeterBrightness(uint8_t duty) {
  ledc_set_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_0, duty);
  ledc_update_duty(LEDC_HIGH_SPEED_MODE, LEDC_CHANNEL_0);
}

// ================= AQUISIÇÃO ADC & CALIBRAÇÃO ============
uint16_t readEnvelopeRaw() {
  uint32_t acc = 0;
  for (int i = 0; i < SAMPLES_PER_READ; i++) {
    acc += analogRead(ADC_ENVELOPE_PIN);
  }
  return (uint16_t)(acc / SAMPLES_PER_READ);
}

// Versão bloqueante — uso exclusivo em setup(), antes do loop() começar.
void calibrateBaselineBlocking() {
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) {
    sum += readEnvelopeRaw();
    delay(5);
  }
  baselineOffset = (uint16_t)(sum / 16);
  emaValue = 0.0f;
  peakHold = 0;
  lastRawNet = 0;
}

// Inicia uma tara sem bloquear o loop(): as 16 amostras são colhidas uma
// por iteração (a cada TARE_SAMPLE_INTERVAL_MS) por stepTareNonBlocking().
void startTareNonBlocking() {
  tareInProgress = true;
  tareSampleCount = 0;
  tareSampleSum = 0;
  tareLastSampleMs = millis();
}

// Chamado a cada iteração do loop(); não faz nada se nenhuma tara estiver em andamento.
void stepTareNonBlocking() {
  if (!tareInProgress) return;
  unsigned long now = millis();
  if (now - tareLastSampleMs < TARE_SAMPLE_INTERVAL_MS) return;
  tareLastSampleMs = now;
  tareSampleSum += readEnvelopeRaw();
  tareSampleCount++;
  if (tareSampleCount >= TARE_SAMPLES) {
    baselineOffset = (uint16_t)(tareSampleSum / TARE_SAMPLES);
    emaValue = 0.0f;
    peakHold = 0;
    lastRawNet = 0;
    tareInProgress = false;
    Serial.printf("# Tara ajustada (offset base = %u).\n", baselineOffset);
  }
}

void handleSerialCommands() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == 'r' || c == 'R') {
      peakHold = 0;
      Serial.println("# Pico zerado.");
    } else if (c == 't' || c == 'T') {
      startTareNonBlocking();
      Serial.println("# Tara iniciada (zerando ruído de fundo)...");
    }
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

// ================= HTML ESTÁTICO NA FLASH (PROGMEM) ======
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="pt-BR">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Calibrador de Ressonância 60 kHz</title>
<style>
  :root{
    --bg:#080b10;--card:#10151e;--card2:#161e2b;--border:#212c3e;
    --accent:#38bdf8;--ok:#34d399;--warn:#fbbf24;--err:#f87171;
    --text:#f1f5f9;--muted:#94a3b8;
  }
  *{box-sizing:border-box;}
  body{font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;background:radial-gradient(circle at top,#111827 0%,#080b10 65%);color:var(--text);margin:0;padding:16px 12px;display:flex;justify-content:center;min-height:100vh;}
  .wrap{max-width:940px;width:100%;}
  header{display:flex;justify-content:space-between;align-items:center;margin-bottom:12px;padding:12px 16px;background:var(--card);border:1px solid var(--border);border-radius:12px;flex-wrap:wrap;gap:10px;}
  .brand{display:flex;align-items:center;gap:10px;}
  .brand svg{width:24px;height:24px;color:var(--accent);flex-shrink:0;}
  h1{font-size:1.1rem;margin:0;letter-spacing:-0.01em;color:#fff;}
  .sub-h{font-size:0.75rem;color:var(--muted);}
  .status-pills{display:flex;align-items:center;gap:8px;flex-wrap:wrap;}
  .pill{display:inline-flex;align-items:center;gap:6px;background:#0c1322;border:1px solid var(--border);padding:5px 11px;border-radius:99px;font-size:0.75rem;font-weight:600;color:var(--ok);}
  .led-dot{width:9px;height:9px;border-radius:50%;background:#334155;transition:all .12s;}
  .led-dot.on{background:#38bdf8;box-shadow:0 0 10px #38bdf8,0 0 18px #38bdf8;}
  #toast{margin-bottom:10px;font-size:0.83rem;color:var(--ok);min-height:1.2em;text-align:center;font-weight:600;}
  .grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(360px,1fr));gap:14px;}
  @media(max-width:420px){.grid{grid-template-columns:1fr;}}
  .card{background:var(--card);border:1px solid var(--border);border-radius:12px;padding:15px;box-shadow:0 8px 24px rgba(0,0,0,.28);}
  .card.full{grid-column:1 / -1;}
  .card-hd{display:flex;align-items:center;justify-content:space-between;margin:0 0 12px 0;padding-bottom:8px;border-bottom:1px solid var(--border);gap:8px;flex-wrap:wrap;}
  .card-hd h2{display:flex;align-items:center;gap:7px;margin:0;font-size:0.82rem;text-transform:uppercase;letter-spacing:0.06em;color:var(--accent);}
  .card-hd svg{width:16px;height:16px;color:var(--accent);}
  .tag{font-size:0.72rem;color:var(--muted);background:var(--card2);padding:2px 8px;border-radius:6px;border:1px solid var(--border);}

  .metrics{display:grid;grid-template-columns:repeat(3,1fr);gap:10px;margin-bottom:12px;}
  @media(max-width:480px){.metrics{grid-template-columns:1fr;}}
  .m-box{background:linear-gradient(135deg,#0d1526,#151f32);border:1px solid var(--border);border-radius:10px;padding:10px 12px;text-align:center;}
  .m-lbl{font-size:0.72rem;text-transform:uppercase;letter-spacing:0.05em;color:var(--muted);margin-bottom:4px;}
  .m-val{font-size:1.55rem;font-weight:800;font-variant-numeric:tabular-nums;color:#fff;}
  .m-val.c-ema{color:var(--accent);}
  .m-val.c-peak{color:var(--ok);}
  .m-sub{font-size:0.72rem;color:var(--muted);margin-top:2px;}

  .meter-wrap{background:#090d14;border:1px solid var(--border);border-radius:10px;padding:10px 12px;margin-bottom:10px;}
  .meter-top{display:flex;justify-content:space-between;font-size:0.78rem;margin-bottom:6px;color:var(--muted);}
  .meter-top strong{color:#fff;}
  .prog-wrap{width:100%;height:12px;background:#05080c;border-radius:99px;overflow:hidden;border:1px solid #1e293b;position:relative;}
  .prog-bar{height:100%;width:0%;background:linear-gradient(90deg,#0284c7,#38bdf8,#34d399);transition:width .12s ease;}

  .kv{display:flex;justify-content:space-between;align-items:center;padding:6px 0;border-bottom:1px solid rgba(33,44,62,.65);font-size:0.83rem;gap:10px;}
  .kv:last-child{border-bottom:none;}
  .k{color:var(--muted);}
  .v{font-weight:600;text-align:right;word-break:break-word;color:#e2e8f0;}
  .badge-inline{display:inline-block;padding:1px 6px;border-radius:4px;font-size:0.72rem;margin-left:5px;}
  .q-good{background:rgba(52,211,153,.15);color:#34d399;border:1px solid rgba(52,211,153,.35);}
  .q-mid{background:rgba(251,191,36,.15);color:#fbbf24;border:1px solid rgba(251,191,36,.35);}
  .q-bad{background:rgba(248,113,113,.15);color:#f87171;border:1px solid rgba(248,113,113,.35);}

  select,input{width:100%;padding:9px 10px;margin-top:6px;background:#080b10;color:#fff;border:1px solid #2b384d;border-radius:8px;font-size:0.83rem;outline:none;}
  select:focus,input:focus{border-color:var(--accent);}
  .btns{display:flex;gap:8px;margin-top:8px;flex-wrap:wrap;}
  button{flex:1;background:#0284c7;color:#fff;border:1px solid rgba(255,255,255,.08);padding:9px 10px;border-radius:8px;font-size:0.79rem;font-weight:600;cursor:pointer;transition:all .15s;}
  button:hover{filter:brightness(1.1);}
  button.sec{background:#1c2536;color:#cbd5e1;}
  button.warn{background:#b45309;}
  button:disabled{opacity:0.55;cursor:wait;}

  /* Plotter de Ressonância */
  .scope-ctrls{display:flex;gap:6px;align-items:center;}
  .scope-btn{flex:none;padding:3px 9px;font-size:0.72rem;border-radius:6px;background:#1c2536;color:#cbd5e1;border:1px solid #2b384d;}
  .scope-btn.hold{background:#b45309;color:#fff;border-color:#fbbf24;}
  .scope-box{position:relative;background:#05080c;border:1px solid #1e293b;border-radius:10px;overflow:hidden;box-shadow:inset 0 0 24px rgba(0,0,0,.78);}
  #plotCanvas{display:block;width:100%;height:190px;}
  .scope-bar{display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;padding:7px 12px;background:#0a0f18;border-top:1px solid #1e293b;font-family:ui-monospace,monospace;font-size:0.73rem;color:#94a3b8;}
  .scope-bar strong{color:#38bdf8;}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div class="brand">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M22 12h-4l-3 9L9 3l-3 9H2"/></svg>
      <div>
        <h1>Calibrador de Ressonância 60 kHz</h1>
        <div class="sub-h">Medidor de Intensidade de Campo • Detector Envoltória GPIO 34</div>
      </div>
    </div>
    <div class="status-pills">
      <span class="pill"><span class="led-dot" id="rfLed"></span><span id="rfStatePill">AGUARDANDO SINAL</span></span>
      <span class="pill">http://calibrador.local</span>
    </div>
  </header>

  <div id="toast"></div>

  <div class="grid">
    <!-- CARD 1: PLOTTER DE RESSONÂNCIA AO VIVO -->
    <div class="card full">
      <div class="card-hd">
        <h2><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><polyline points="22 12 18 12 15 21 9 3 6 12 2 12"/></svg>Curva de Sintonia em Tempo Real (60 kHz)</h2>
        <div class="scope-ctrls">
          <button class="scope-btn" onclick="resetPeak()">Zerar Pico (R)</button>
          <button class="scope-btn" onclick="doTare()">Tara Ruído (T)</button>
          <button class="scope-btn" id="btnHold" onclick="toggleHold()">HOLD</button>
        </div>
      </div>

      <div class="metrics">
        <div class="m-box">
          <div class="m-lbl">Sinal Instantâneo</div>
          <div class="m-val" id="valRaw">0</div>
          <div class="m-sub" id="valMv">0 mV (ADC 12-bit)</div>
        </div>
        <div class="m-box">
          <div class="m-lbl">Média Filtrada (EMA)</div>
          <div class="m-val c-ema" id="valEma">0</div>
          <div class="m-sub">Estabilizada (64x oversamp.)</div>
        </div>
        <div class="m-box">
          <div class="m-lbl">Pico Máximo (Peak Hold)</div>
          <div class="m-val c-peak" id="valPeak">0</div>
          <div class="m-sub" id="valPeakMv">0 mV de pico</div>
        </div>
      </div>

      <div class="meter-wrap">
        <div class="meter-top">
          <span>Aproximação do Pico Atual</span>
          <strong id="pctPeak">0% do Pico</strong>
        </div>
        <div class="prog-wrap"><div class="prog-bar" id="tuneBar"></div></div>
      </div>

      <div class="scope-box">
        <canvas id="plotCanvas"></canvas>
        <div class="scope-bar">
          <span>Entrada: <strong>GPIO 34 (ADC1_CH6)</strong></span>
          <span>Tara Base: <strong id="baseOff">0</strong></span>
          <span>Guia: <strong>Deslize a bobina no ferrite até maximizar a curva azul</strong></span>
        </div>
      </div>
    </div>

    <!-- CARD 2: PROCEDIMENTO DE SINTONIA -->
    <div class="card">
      <div class="card-hd">
        <h2><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="10"/><line x1="12" y1="16" x2="12" y2="12"/><line x1="12" y1="8" x2="12.01" y2="8"/></svg>Guia Rápido de Bancada</h2>
        <span class="tag">3 a 5 cm</span>
      </div>
      <div class="kv"><span class="k">1. Modo da Minitorre</span><span class="v">Calibrar (CW 100%)</span></div>
      <div class="kv"><span class="k">2. Posição do Sensor</span><span class="v">3,3 mH paralelo a ~4 cm</span></div>
      <div class="kv"><span class="k">3. Zerar Ruído Inicial</span><span class="v">Clique em "Tara Ruído (T)"</span></div>
      <div class="kv"><span class="k">4. Ponto de Ressonância</span><span class="v">Máximo na linha verde (Pico)</span></div>
      <div class="btns">
        <button onclick="resetPeak()">Zerar Pico Máximo</button>
        <button class="warn" onclick="doTare()">Fazer Tara (Zerar Fundo)</button>
      </div>
    </div>

    <!-- CARD 3: CONEXÃO WI-FI & HARDWARE -->
    <div class="card">
      <div class="card-hd">
        <h2><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M5 12.55a11 11 0 0 1 14.08 0"/><path d="M1.42 9a16 16 0 0 1 21.16 0"/><path d="M8.53 16.11a6 6 0 0 1 6.95 0"/><line x1="12" y1="20" x2="12.01" y2="20"/></svg>Rede Wi-Fi & Hardware</h2>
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
    </div>
  </div>
</div>

<script>
const MAX_HIST = 140;
let histEma = [];
let histRaw = [];
let currentPeak = 0;
let holdPlot = false;
let scanTries = 0;

function showMsg(t){ document.getElementById('toast').innerText = t; }

function toggleHold(){
  holdPlot = !holdPlot;
  const btn = document.getElementById('btnHold');
  btn.classList.toggle('hold', holdPlot);
  btn.innerText = holdPlot ? 'PAUSADO' : 'HOLD';
}

function resetPeak(){
  fetch('/reset-peak').then(r=>r.text()).then(t=>{
    currentPeak = 0;
    showMsg(t);
    pollMetrics();
  });
}

function doTare(){
  fetch('/tare').then(r=>r.text()).then(t=>{
    histEma = [];
    histRaw = [];
    currentPeak = 0;
    showMsg(t);
    pollMetrics();
  });
}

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
    setTimeout(pollStatus, 2500);
  });
}

function drawPlot(){
  const canvas = document.getElementById('plotCanvas');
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

  // Grade estilo instrumento
  ctx.strokeStyle = '#121b2a';
  ctx.lineWidth = 1;
  for(let i=1;i<10;i++){
    const x = (w / 10) * i;
    ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, h); ctx.stroke();
  }
  for(let j=1;j<4;j++){
    const y = (h / 4) * j;
    ctx.beginPath(); ctx.moveTo(0, y); ctx.lineTo(w, y); ctx.stroke();
  }

  const maxData = Math.max(currentPeak, ...histEma, 150);
  const scaleMax = Math.min(4095, Math.ceil((maxData * 1.18) / 50) * 50);

  const padTop = 18;
  const padBot = 16;
  const plotH = h - padTop - padBot;

  const valToY = (v) => padTop + plotH - (Math.min(v, scaleMax) / scaleMax) * plotH;

  ctx.fillStyle = '#475569';
  ctx.font = '10px monospace';
  ctx.fillText('Escala Max: ' + scaleMax + ' (' + Math.round((scaleMax * 3300)/4095) + ' mV)', 8, 12);

  // Linha de Pico Máximo (Peak Hold)
  if(currentPeak > 0){
    const yPeak = valToY(currentPeak);
    ctx.strokeStyle = 'rgba(52, 211, 153, 0.75)';
    ctx.setLineDash([5, 4]);
    ctx.lineWidth = 1.4;
    ctx.beginPath();
    ctx.moveTo(0, yPeak);
    ctx.lineTo(w, yPeak);
    ctx.stroke();
    ctx.setLineDash([]);
    ctx.fillStyle = '#34d399';
    ctx.fillText('PICO: ' + currentPeak, w - 78, Math.max(12, yPeak - 4));
  }

  if(histEma.length > 1){
    const stepX = w / (MAX_HIST - 1);
    const startX = w - (histEma.length - 1) * stepX;

    // Preenchimento sob a curva EMA
    const grad = ctx.createLinearGradient(0, padTop, 0, h - padBot);
    grad.addColorStop(0, 'rgba(56, 189, 248, 0.28)');
    grad.addColorStop(1, 'rgba(56, 189, 248, 0.0)');
    ctx.fillStyle = grad;
    ctx.beginPath();
    ctx.moveTo(startX, h - padBot);
    for(let i=0;i<histEma.length;i++){
      ctx.lineTo(startX + i * stepX, valToY(histEma[i]));
    }
    ctx.lineTo(startX + (histEma.length - 1) * stepX, h - padBot);
    ctx.closePath();
    ctx.fill();

    // Curva principal EMA
    ctx.strokeStyle = '#38bdf8';
    ctx.lineWidth = 2.4;
    ctx.shadowColor = '#38bdf8';
    ctx.shadowBlur = 6;
    ctx.beginPath();
    for(let i=0;i<histEma.length;i++){
      const x = startX + i * stepX;
      const y = valToY(histEma[i]);
      if(i===0) ctx.moveTo(x, y);
      else ctx.lineTo(x, y);
    }
    ctx.stroke();
    ctx.shadowBlur = 0;

    // Ponto atual na ponta direita
    const lastX = startX + (histEma.length - 1) * stepX;
    const lastY = valToY(histEma[histEma.length - 1]);
    ctx.fillStyle = '#fff';
    ctx.beginPath();
    ctx.arc(lastX, lastY, 3.5, 0, Math.PI * 2);
    ctx.fill();
  }

  ctx.restore();
}

function pollMetrics(){
  if(document.hidden || holdPlot) return;
  fetch('/api/metrics').then(r=>r.json()).then(d=>{
    document.getElementById('valRaw').innerText = d.raw;
    document.getElementById('valMv').innerText = Math.round((d.raw * 3300)/4095) + ' mV (ADC 12-bit)';
    document.getElementById('valEma').innerText = d.ema;
    document.getElementById('valPeak').innerText = d.peak;
    document.getElementById('valPeakMv').innerText = Math.round((d.peak * 3300)/4095) + ' mV de pico';
    document.getElementById('baseOff').innerText = d.base;

    currentPeak = d.peak;
    const pct = d.peak > 0 ? Math.min(100, Math.round((d.ema / d.peak) * 100)) : 0;
    document.getElementById('pctPeak').innerText = pct + '% do Pico';
    document.getElementById('tuneBar').style.width = pct + '%';

    const led = document.getElementById('rfLed');
    const pill = document.getElementById('rfStatePill');
    if(d.ema > 25){
      led.classList.add('on');
      pill.innerText = 'CAMPO 60 kHz DETECTADO';
      pill.style.color = '#34d399';
    } else {
      led.classList.remove('on');
      pill.innerText = 'AGUARDANDO PORTADORA';
      pill.style.color = '#fbbf24';
    }

    histEma.push(d.ema);
    histRaw.push(d.raw);
    if(histEma.length > MAX_HIST){ histEma.shift(); histRaw.shift(); }
    drawPlot();
  }).catch(()=>{});
}

function qualityBadge(goodCond, midCond, label){
  const cls = goodCond ? 'q-good' : (midCond ? 'q-mid' : 'q-bad');
  return '<span class="badge-inline ' + cls + '">' + label + '</span>';
}

function pollStatus(){
  fetch('/api/status').then(r=>r.json()).then(d=>{
    const rssiNum = parseInt(d.rssi);
    const rssiTag = !isNaN(rssiNum)
      ? qualityBadge(rssiNum >= -65, rssiNum >= -78, rssiNum >= -65 ? 'Forte' : (rssiNum >= -78 ? 'Bom' : 'Fraco'))
      : '';
    document.getElementById('staInfo').innerHTML = d.staInfo + ' (' + d.rssi + ')' + rssiTag;
    document.getElementById('apInfo').innerText = d.apInfo;
    document.getElementById('uptimeTag').innerText = 'Up: ' + d.uptime;
    document.getElementById('hwHealth').innerText = d.heapFree + ' KB livres | ' + d.tempC + ' °C | ' + d.rstReason;

    const ssidInput = document.getElementById('wifiSsid');
    if(!ssidInput.value && d.savedSsid) ssidInput.value = d.savedSsid;
  }).catch(()=>{});
}

drawPlot();
pollMetrics();
pollStatus();
setInterval(pollMetrics, 120);
setInterval(pollStatus, 2000);
</script>
</body>
</html>
)rawliteral";

// ================= ROTAS DA PÁGINA E API JSON ============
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

void handleRoot() {
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html", INDEX_HTML);
}

void handleApiMetrics() {
  char json[128];
  snprintf(json, sizeof(json),
    "{\"raw\":%u,\"ema\":%u,\"peak\":%u,\"base\":%u}",
    lastRawNet, (uint16_t)emaValue, peakHold, baselineOffset);
  server.send(200, "application/json", json);
}

void handleApiStatus() {
  unsigned long upSec = millis() / 1000;
  char upBuf[24];
  snprintf(upBuf, sizeof(upBuf), "%luh %02lum %02lus", upSec / 3600, (upSec % 3600) / 60, upSec % 60);

  String staInfo = (WiFi.status() == WL_CONNECTED)
    ? (WiFi.SSID() + " - " + WiFi.localIP().toString())
    : ("Desconectado (" + savedSsid + ")");
  String rssiStr = (WiFi.status() == WL_CONNECTED) ? (String(WiFi.RSSI()) + " dBm") : "--";
  String apInfo  = String(AP_SSID) + " (" + WiFi.softAPIP().toString() + ")";

  char json[480];
  snprintf(json, sizeof(json),
    "{\"staInfo\":\"%s\",\"rssi\":\"%s\",\"apInfo\":\"%s\",\"savedSsid\":\"%s\",\"uptime\":\"%s\","
    "\"heapFree\":%u,\"tempC\":\"%.1f\",\"rstReason\":\"%s\"}",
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

void handleResetPeak() {
  peakHold = 0;
  Serial.println("# Pico zerado via Web.");
  server.send(200, "text/plain", "Pico máximo zerado!");
}

void handleTare() {
  startTareNonBlocking();
  Serial.println("# Tara iniciada via Web (zerando ruído de fundo)...");
  server.send(200, "text/plain", "Tara iniciada! Aguarde cerca de 100ms para o ruido de fundo ser zerado.");
}

void handleWifiScan() {
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_FAILED) {
    // Libera o rádio da tentativa de reconexão STA sem bloquear o loop();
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

  prefs.begin("calibrador", false);
  prefs.putString("wifi_ssid", savedSsid);
  prefs.putString("wifi_pass", savedPass);
  prefs.end();

  WiFi.disconnect(false);
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());

  server.send(200, "text/plain", "Credenciais salvas na Flash! Conectando em \"" + savedSsid + "\"...");
}

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);
  analogSetPinAttenuation(ADC_ENVELOPE_PIN, ADC_11db);
  setupLedMeter();

  // Ativa Hardware Watchdog de 6 segundos
  esp_task_wdt_config_t wdt_cfg = {
    .timeout_ms = 6000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  if (esp_task_wdt_init(&wdt_cfg) != ESP_OK) {
    Serial.println("# AVISO: esp_task_wdt_init falhou (timeout/panic configurado pode nao estar em vigor).");
  }
  esp_task_wdt_add(NULL);

  delay(200);
  calibrateBaselineBlocking();

  // Detecta 3 religamentos rápidos (< 10s) para resetar apenas as credenciais Wi-Fi
  prefs.begin("calibrador", false);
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

  savedSsid = prefs.getString("wifi_ssid", DEFAULT_WIFI_SSID);
  savedPass = prefs.getString("wifi_pass", DEFAULT_WIFI_PASS);
  prefs.end();

  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(true);
  delay(100);
  WiFi.softAP(AP_SSID, AP_PASS);
  if (savedSsid.length() > 0) {
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  }

  Serial.println("\n=== CALIBRADOR DE RESSONANCIA 60 kHz (WEB + SERIAL) ===");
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
    Serial.println("mDNS ativo: http://calibrador.local");
  }

  server.on("/", handleRoot);
  server.on("/api/metrics", handleApiMetrics);
  server.on("/api/status", handleApiStatus);
  server.on("/api/wifi-scan", handleWifiScan);
  server.on("/set-wifi", HTTP_POST, handleSetWifi);
  server.on("/reset-peak", handleResetPeak);
  server.on("/tare", handleTare);
  server.begin();
}

void loop() {
  esp_task_wdt_reset();
  handleSerialCommands();
  stepTareNonBlocking();

  unsigned long nowMs = millis();

  if (!bootCountCleared && nowMs > 10000) {
    bootCountCleared = true;
    prefs.begin("calibrador", false);
    prefs.putInt("boot_cnt", 0);
    prefs.end();
  }

  if (!wifiScanRunning && savedSsid.length() > 0 && WiFi.status() != WL_CONNECTED && (nowMs - lastWifiReconnectAttempt > 30000)) {
    lastWifiReconnectAttempt = nowMs;
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  }

  uint16_t raw = readEnvelopeRaw();
  lastRawNet = (raw > baselineOffset) ? (raw - baselineOffset) : 0;

  emaValue += EMA_ALPHA * ((float)lastRawNet - emaValue);
  if (lastRawNet > peakHold) peakHold = lastRawNet;

  // Escala dinâmica no LED azul onboard (GPIO 2)
  uint16_t fullScale = (peakHold > 120) ? peakHold : 120;
  int brightness = constrain(map((long)emaValue, 0, fullScale, 0, 255), 0, 255);
  setLedMeterBrightness((uint8_t)brightness);

  if (nowMs - lastSerialMillis >= SERIAL_INTERVAL_MS) {
    lastSerialMillis = nowMs;
    Serial.printf("Sinal:%u\tMedia:%u\tPico:%u\n", lastRawNet, (uint16_t)emaValue, peakHold);
  }

  server.handleClient();
}