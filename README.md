# Minitorre Atômica 60 kHz (WWVB & JJY) com ESP32

Transmissor doméstico de sinais horários de baixa frequência (**60 kHz**) baseado em **ESP32 DevKit V1**, sincronizado via **GPS (u-blox NEO-6M)** e **NTP**, com estágio de potência diferencial via **Ponte H L9110S** acoplada a uma antena ressonante de ferrite.

Projetado para sincronizar relógios e relógios de pulso controlados por rádio (como **Citizen Eco-Drive H800**, Casio Wave Ceptor/G-Shock Multiband 6 e relógios de parede atômicos) em regiões fora da área de cobertura das torres oficiais.

---

## Principais Recursos

* **Multi-protocolo em 60 kHz:** Suporte nativo a **WWVB** (NIST — UTC puro, ideal para relógios configurados nas Américas, como `MAO` / `NYC` / `DEN` / `LAX`) e **JJY** (NICT — JST `UTC+9`).
* **Saída Diferencial em Contra-Fase (180°):** Utiliza dois canais PWM do ESP32 (`LEDC` hardware timer) invertidos em fase para dobrar a excursão de tensão na Ponte H **L9110S**, ampliando o alcance magnético em relação à ligação direta em pino GPIO.
* **Cascata Inteligente de Tempo:**
  1. **Satélite GPS (NEO-6M):** Fonte primária com precisão atômica (parser NMEA nativo sem bibliotecas pesadas).
  2. **NTP (Wi-Fi):** Backup automático caso o sinal de GPS seja obstruído em ambientes internos.
  3. **Sincronismo Local via Navegador:** Fallback manual offline.
  4. **Holdover Interno:** Mantém a base de tempo operando mesmo sem rede ou satélites temporários.
* **Interface Web Responsiva (Zero-RAM PROGMEM):**
  * Gerenciador dinâmico de Wi-Fi com varredura assíncrona (`WiFi.scanNetworks(true)`) sem interromper a modulação de RF.
  * Seletor de protocolo (`WWVB`, `JJY`, `Calibração CW 100%` e `Standby`).
  * Modo Inteligente (burst de 10 minutos ao ligar + janelas automáticas às `02:00`, `03:00` e `04:00`) ou Transmissão Contínua 24h.
  * Telemetria em tempo real de satélites, HDOP, sentenças NMEA e fuso horário persistente na Flash (`NVS`).
* **Retorno Visual & mDNS:** LED azul onboard (`GPIO 2`) espelha os pulsos de modulação em tempo real (`0,2s`, `0,5s`, `0,8s`) e acesso simplificado via `http://minitorre.local` (ou AP direto `Minitorre-JJY` em `192.168.4.1`).
* **Reset de Wi-Fi sem Computador:** Ligar e desligar a alimentação 3 vezes seguidas em menos de 10 segundos limpa apenas as credenciais de rede salvas na Flash.

---

## Lista de Materiais (BOM)

* **1x** ESP32 DevKit V1 (30 pinos)
* **1x** Módulo GPS GY-GPS6MV2 (u-blox NEO-6M) com antena cerâmica ativa
* **1x** Módulo Ponte H L9110S
* **1x** Bastão de ferrite de 100 mm com bobina de 60 kHz (aprox. 320 µH)
* **1x** Capacitor de polipropileno de **22 nF / 400V** (tanque ressonante LC em 60 kHz)
* **1x** Resistor de **20 Ω** (limitação de corrente na saída da Ponte H)

---

## Esquema de Ligação (sem protoboard)

Montagem ponto a ponto com jumpers fêmea-fêmea entre os módulos e solda direta no tanque LC da antena. Detalhes completos em [`docs/esquema_ligacao.md`](docs/esquema_ligacao.md).

![Esquema de ligação da Minitorre Atômica 60 kHz](docs/esquema_ligacao.svg)

Esquema do 2º ESP32 (Calibrador de Ressonância / Detector de Envoltória), usado apenas durante o ajuste do tanque LC:

![Esquema do Calibrador de Ressonância](docs/esquema_calibrador.svg)

## Pinagem (ESP32 DevKit V1)

| Periférico | Pino do Módulo | Pino do ESP32 | Observação |
| :--- | :--- | :--- | :--- |
| **GPS NEO-6M** | `VCC` | `3V3` ou `VIN` (5V) | Placa possui regulador 3,3V |
| **GPS NEO-6M** | `GND` | `GND` | Terra comum |
| **GPS NEO-6M** | `TX` | `GPIO 16` (RX2) | UART2 Nativa |
| **GPS NEO-6M** | `RX` | `GPIO 17` (TX2) | UART2 Nativa |
| **Ponte H L9110S** | `VCC` / `GND` | `VIN` (5V) / `GND` | Alimentação do estágio de potência |
| **Ponte H L9110S** | `A-IA` | `GPIO 18` | Portadora 60 kHz (Fase 0°) |
| **Ponte H L9110S** | `A-IB` | `GPIO 19` | Portadora 60 kHz (Contra-fase 180°) |
| **Status LED** | Onboard Blue LED | `GPIO 2` | Espelha modulação AM em tempo real |

### Montagem da Antena Ressonante (Tanque LC)
1. Ligue o **capacitor de polipropileno de 22 nF** em paralelo com os dois terminais da **bobina principal** do bastão de ferrite (isole a bobina secundária menor).
2. Ligue o **resistor de 20 Ω** em série com um dos lados do tanque LC.
3. Conecte os dois terminais resultantes nos bornes de saída **`MOTOR A`** da Ponte H L9110S.

---

## Como Usar

1. Grave o firmware `transmissor_minitorre.ino` no ESP32 (Arduino IDE com suporte a placas ESP32).
2. Caso nenhuma rede Wi-Fi esteja configurada, conecte-se ao Access Point **`Minitorre-JJY`** (senha: `1357902468`) e acesse **`http://192.168.4.1`**.
3. Configure sua rede Wi-Fi de 2,4 GHz e o fuso horário local. Nas próximas inicializações, acesse diretamente via **`http://minitorre.local`**.
4. Posicione o bastão de ferrite da torre **paralelo** ao relógio (a 1–2 metros de distância, longe de fontes chaveadas ou monitores) e acione a recepção manual (`RX`) no relógio.

---

## Referências Técnicas e Inspirações

Este projeto foi desenvolvido combinando especificações oficiais de radiodifusão horária e implementações open-source da comunidade:

* **Especificação Oficial WWVB (NIST):**
  * Lombardi, M. A., & Nelson, G. K. (2014). *WWVB: A Half Century of Delivering Accurate Frequency and Time by Radio*. Journal of Research of the National Institute of Standards and Technology, 119, 25–54. [Link ResearchGate](https://www.researchgate.net/publication/269221918_WWVB_A_Half_Century_of_Delivering_Accurate_Frequency_and_Time_by_Radio)
* **Implementação de Referência WWVB + GPS:**
  * JonMackey — *WWVB Simulator (STM32 + u-blox NEO-6M)*: [Artigo no Instructables](https://www.instructables.com/WWVB-Simulator/) | [Repositório GitHub](https://github.com/JonMackey/WWVB-Simulator)
* **Implementação de Referência JJY + Interface Web:**
  * Olaf Krawczyk — *JJY Signal Simulator (ESP8266 + Interface Web & Agendamento)*: [Artigo Técnico](https://olafkrawczyk.com/journal/jjy-signal-simulator/) | [Repositório GitHub](https://github.com/olafkrawczyk/jjy-simulator/) | [Manual do Usuário](https://github.com/olafkrawczyk/jjy-simulator/blob/main/docs/USER_MANUAL.md) | [Case 3D (MakerWorld)](https://makerworld.com/pt/models/2831235-jjy-simulator-enclosure)
