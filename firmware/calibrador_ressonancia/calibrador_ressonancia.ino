#include <Arduino.h>

// ================= CALIBRADOR DE RESSONÂNCIA (60 kHz) ====
// Roda em um 2º ESP32, separado da Minitorre transmissora.
// Lê a tensão DC de um detector de envoltória (diodo + RC)
// acoplado a uma pequena bobina de captação próxima à antena
// de ferrite, e reporta a intensidade do campo de 60 kHz.
// Uso: ajuste o capacitor/posição do ferrite da Minitorre até
// maximizar a leitura (pico de ressonância em 60 kHz).

static const int ADC_ENVELOPE_PIN = 34; // Detector de envoltória (ADC1_CH6, só entrada)
static const int LED_METER_PIN    = 2;  // LED azul onboard como medidor analógico (mais sinal = mais brilho)

static const int SAMPLES_PER_READ        = 64;  // Oversampling para reduzir ruído do ADC
static const unsigned long PRINT_INTERVAL_MS = 80;
static const float EMA_ALPHA             = 0.25f; // Suavização da leitura exibida

uint16_t peakHold = 0;
float emaValue = 0.0f;
unsigned long lastPrintMillis = 0;

uint16_t readEnvelopeRaw() {
  uint32_t acc = 0;
  for (int i = 0; i < SAMPLES_PER_READ; i++) {
    acc += analogRead(ADC_ENVELOPE_PIN);
  }
  return (uint16_t)(acc / SAMPLES_PER_READ);
}

void handleSerialCommands() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == 'r' || c == 'R') {
      peakHold = 0;
      Serial.println("# Pico zerado.");
    }
  }
}

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);           // 0..4095
  analogSetPinAttenuation(ADC_ENVELOPE_PIN, ADC_11db); // Faixa plena ~0..3.3V
  pinMode(LED_METER_PIN, OUTPUT);

  Serial.println("\n=== CALIBRADOR DE RESSONANCIA 60 kHz ===");
  Serial.println("Aproxime a bobina de captacao da antena da Minitorre (modo CW 100%).");
  Serial.println("Ajuste o capacitor/posicao do ferrite para maximizar a leitura.");
  Serial.println("Envie 'r' pelo Serial Monitor para zerar o pico. Abra o Serial Plotter para ver o grafico.");
}

void loop() {
  handleSerialCommands();

  uint16_t raw = readEnvelopeRaw();
  emaValue += EMA_ALPHA * ((float)raw - emaValue);
  if (raw > peakHold) peakHold = raw;

  int brightness = constrain(map((long)emaValue, 0, 4095, 0, 255), 0, 255);
  analogWrite(LED_METER_PIN, brightness);

  unsigned long nowMs = millis();
  if (nowMs - lastPrintMillis >= PRINT_INTERVAL_MS) {
    lastPrintMillis = nowMs;
    Serial.printf("Instantaneo:%u\tMedia:%u\tPico:%u\n", raw, (uint16_t)emaValue, peakHold);
  }
}
