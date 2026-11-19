# Esquema de Ligação — Minitorre Atômica 60 kHz

Este documento descreve a ligação elétrica dos dois módulos do projeto:

1. **Transmissor Minitorre** (ESP32 #1 + GPS + Ponte H + antena de ferrite)
2. **Calibrador de Ressonância** (ESP32 #2 + detector de envoltória)

---

## 1. Visão geral (diagrama de blocos)

```
                         ┌──────────────────────────┐
                         │      ESP32 DevKit V1      │
                         │        (Transmissor)      │
                         │                            │
   GPS GY-GPS6MV2        │                            │
   (u-blox NEO-6M)       │                            │
   ┌────────────┐  TX ───┤ GPIO16 (RX2)               │
   │  3V3  GND  │  RX ───┤ GPIO17 (TX2)               │
   └────┬────┬──┘        │                            │
        │    │           │                  GPIO18 ───┼──► L9110S  A-IA
      3V3   GND          │                  GPIO19 ───┼──► L9110S  A-IB
                         │                            │
                         │                   GPIO2 ───┼──► LED azul onboard
                         └──────────────────┬─────────┘
                                             │ VIN(5V) / GND
                                             ▼
                                   ┌──────────────────┐
                                   │   Ponte H L9110S  │
                                   │                   │
                                   │  MOTOR A (+) ─────┼──┐
                                   │  MOTOR A (-) ─────┼──┤   Tanque LC
                                   └───────────────────┘  │  (antena ferrite)
                                                           │
                                             ┌─────────────┴─────────────┐
                                             │   R 20Ω ── C 22nF/400V    │
                                             │        em paralelo com    │
                                             │   bobina de ferrite ~320µH│
                                             └────────────────────────────┘
```

```
                         ┌──────────────────────────┐
                         │      ESP32 DevKit V1      │
                         │   (Calibrador — unidade   │
                         │        separada)          │
                         │                            │
   Bobina de captação ───┤                            │
   + diodo detector ─────┤ GPIO34 (ADC1_CH6)          │
   + filtro RC           │                  GPIO2 ───┼──► LED medidor
                         └──────────────────┬─────────┘
                                             │ VIN(5V) / GND
```

---

## 2. Transmissor Minitorre — pinagem (ESP32 #1)

| Periférico | Pino do módulo | Pino do ESP32 | Observação |
| :--- | :--- | :--- | :--- |
| GPS NEO-6M | `VCC` | `3V3` ou `VIN` (5V) | Módulo possui regulador 3,3V onboard |
| GPS NEO-6M | `GND` | `GND` | Terra comum com o ESP32 |
| GPS NEO-6M | `TX` | `GPIO 16` (RX2) | UART2 nativa — **não usar `Serial.begin` nesta UART** |
| GPS NEO-6M | `RX` | `GPIO 17` (TX2) | UART2 nativa |
| Ponte H L9110S | `VCC` | `VIN` (5V) | Alimentação do estágio de potência |
| Ponte H L9110S | `GND` | `GND` | Terra comum |
| Ponte H L9110S | `A-IA` | `GPIO 18` | Portadora 60 kHz — fase 0° (LEDC canal 0, `hpoint=0`) |
| Ponte H L9110S | `A-IB` | `GPIO 19` | Portadora 60 kHz — contra-fase 180° (LEDC canal 1, `hpoint=128`) |
| LED de status | Onboard (azul) | `GPIO 2` | Espelha a portadora: 0,2s / 0,5s / 0,8s conforme o bit |

**Por que contra-fase diferencial?** Os dois canais `LEDC` do ESP32 geram a mesma onda de 60 kHz, 50% de duty, mas deslocada 180° uma da outra (`hpoint` 0 e 128 dentro do mesmo período). A Ponte H L9110S aplica essa diferença de fase diretamente sobre o tanque LC (bornes `MOTOR A`), dobrando a excursão de tensão pico a pico em relação a acionar apenas um lado com GND fixo — e, portanto, dobrando a corrente de excitação na bobina de ferrite sem exigir uma tensão de alimentação maior.

### 2.1 Tanque LC (antena ressonante)

1. Capacitor de polipropileno **22 nF / 400V** em paralelo com a **bobina principal** do bastão de ferrite de 100 mm (~320 µH). Isolar/não usar a bobina secundária menor, se houver.
2. Resistor de **20 Ω** em série com um dos terminais do tanque LC (limita a corrente de pico e amortece levemente o Q para estabilidade).
3. Os dois terminais resultantes (R + tanque LC) vão para os bornes de saída **`MOTOR A`** da Ponte H L9110S.
4. Frequência de ressonância teórica: `f = 1 / (2π√(LC))` ≈ `1 / (2π√(320µH × 22nF))` ≈ **60 kHz** — ajuste fino feito na prática com o **Calibrador de Ressonância** (seção 3).

### 2.2 Posicionamento físico

- Mantenha o bastão de ferrite **paralelo** ao relógio alvo, a 1–2 metros de distância.
- Afaste de fontes chaveadas (fontes de notebook, dimmers, monitores CRT/LCD com clock switching) que geram ruído de banda próxima a 60 kHz.
- O cabeamento entre a Ponte H e o tanque LC deve ser o mais curto possível para minimizar indutância parasita.

---

## 3. Calibrador de Ressonância — pinagem (ESP32 #2)

Unidade **separada** da Minitorre, usada apenas durante o ajuste do tanque LC (com a Minitorre em **Modo Calibração / CW 100%**).

| Periférico | Pino do módulo | Pino do ESP32 | Observação |
| :--- | :--- | :--- | :--- |
| Detector de envoltória | Saída DC do filtro RC | `GPIO 34` (ADC1_CH6) | Pino somente-entrada, sem resistor de pull — ideal para ADC |
| LED medidor | Onboard (azul) | `GPIO 2` | Brilho proporcional à intensidade do campo captado |

### 3.1 Circuito do detector de envoltória

```
  Bobina de        Diodo (1N5819 / 1N60)        Filtro RC             GPIO34
  captação      ┌──►|───┬──────────────────┬─────────────────────────► (ADC)
  (algumas   ───┤       │                  │
  voltas de     │       R ~10kΩ      C ~10nF (para GND)
  fio esmaltado)└───────┴──────────────────┴─────► GND
```

- A bobina de captação (poucas voltas de fio esmaltado, sem núcleo ou com núcleo pequeno) fica próxima ao bastão de ferrite da Minitorre e capta parte do campo magnético de 60 kHz por indução.
- O diodo retifica a onda captada; o filtro RC (R ~10 kΩ, C ~10 nF) suaviza a retificação em uma tensão DC proporcional à amplitude do campo — esse é o "detector de envoltória".
- Essa tensão DC (0–3,3V) entra no `GPIO 34` do ESP32 calibrador.

### 3.2 Procedimento de calibração

1. Ligue a Minitorre em **Modo Calibração (CW 100%)** pela interface web (`http://minitorre.local`).
2. Ligue o ESP32 calibrador com o firmware `calibrador_ressonancia.ino` e abra o **Serial Plotter** (115200 baud).
3. Aproxime a bobina de captação do bastão de ferrite da Minitorre.
4. Ajuste a posição relativa das bobinas e/ou o valor do capacitor de 22 nF (ou adicione um trimmer em paralelo) até observar o **maior valor possível** de `Instantaneo`/`Media` no Serial Plotter — esse é o ponto de ressonância em 60 kHz.
5. Envie `r` pelo Serial Monitor para zerar o `Pico` e repetir o ajuste fino, comparando leituras.
6. Volte a Minitorre para o modo **WWVB** ou **JJY** normal após concluir o ajuste.

---

## 4. Referências

Ver `README.md` na raiz do repositório para a lista completa de materiais (BOM), instruções de uso e referências técnicas (NIST Lombardi & Nelson 2014, JonMackey WWVB-Simulator, Olaf Krawczyk jjy-simulator).
