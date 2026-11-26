#!/usr/bin/env python3
"""Gera a biblioteca de simbolos do projeto (minitorre.kicad_sym).
Todos os pinos sao 'passive' (evita ERC de 'power input not driven' sem
PWR_FLAG, conforme o fluxo da skill kicad-pcb-builder)."""
import os

OUT = os.path.join(os.path.dirname(__file__), "minitorre.kicad_sym")

def pin(name, number, x, y, rot, length=2.54):
    return f'''\t\t\t(pin passive line
\t\t\t\t(at {x} {y} {rot})
\t\t\t\t(length {length})
\t\t\t\t(name "{name}" (effects (font (size 1.27 1.27))))
\t\t\t\t(number "{number}" (effects (font (size 1.27 1.27))))
\t\t\t)
'''

def symbol_header(name, ref, value, fp, w, h, show_pin_names=True):
    return f'''\t(symbol "{name}"
\t\t(pin_names (offset 0.762){"" if show_pin_names else " (hide yes)"})
\t\t(exclude_from_sim no)
\t\t(in_bom yes)
\t\t(on_board yes)
\t\t(property "Reference" "{ref}" (at 0 {h/2+2.54} 0) (effects (font (size 1.27 1.27))))
\t\t(property "Value" "{value}" (at 0 {h/2+1.27} 0) (effects (font (size 1.27 1.27))))
\t\t(property "Footprint" "minitorre:{fp}" (at 0 0 0) (effects (font (size 1.27 1.27)) (hide yes)))
\t\t(property "Datasheet" "~" (at 0 0 0) (effects (font (size 1.27 1.27)) (hide yes)))
\t\t(symbol "{name}_0_1"
\t\t\t(rectangle (start {-w/2} {h/2}) (end {w/2} {-h/2})
\t\t\t\t(stroke (width 0.254) (type default)) (fill (type background))
\t\t\t)
\t\t)
\t\t(symbol "{name}_1_1"
'''

LIB_HEAD = '''(kicad_symbol_lib
\t(version 20241209)
\t(generator "minitorre-gerar_kicad")
\t(generator_version "9.0")
'''

body = LIB_HEAD

# ---------------------------------------------------------------------------
# U1: ESP32 DevKit V1 30P -- pinos esquerda (1-15, de cima p/ baixo) e
# direita (16-30, de cima p/ baixo), nomes = pinagem fisica real do board
# (confirmada em README.md / docs/esquema_ligacao.svg / firmware .ino).
# ---------------------------------------------------------------------------
left_names = ["EN","3V3","GPIO36","GPIO39","GPIO34","GPIO35","GND",
              "GPIO32","GPIO33","GPIO16_RX2","GPIO17_TX2","GPIO25","GPIO26","GPIO27","GPIO14"]
right_names = ["GPIO23","GPIO22","VIN_5V","GPIO21","GPIO5","GND2","GPIO4",
               "GPIO15","GPIO18","GPIO19","GPIO13","GPIO12","GPIO9","GPIO10","GPIO0"]

n = 15
pitch = 2.54
h = (n - 1) * pitch + 2*pitch
w = 25.4 + 2*5.08  # corpo + comprimento dos pinos (so pra visual)
y0 = (n - 1) * pitch / 2

body += symbol_header("ESP32_DevKitV1_30P", "U", "ESP32_DevKitV1_30P", "ESP32_DevKitV1_30P", 20.32, h)
for i, nm in enumerate(left_names):
    body += pin(nm, i + 1, -10.16 - 5.08, round(y0 - i*pitch, 2), 0, length=5.08)  # aponta p/ direita (entra no corpo)
for i, nm in enumerate(right_names):
    body += pin(nm, i + 16, 10.16 + 5.08, round(y0 - i*pitch, 2), 180, length=5.08)  # aponta p/ esquerda
body += "\t\t)\n\t\t(embedded_fonts no)\n\t)\n"

# ---------------------------------------------------------------------------
# U2: GPS GY-GPS6MV2 -- 4 pinos (VCC, GND, TX, RX)
# ---------------------------------------------------------------------------
gps_names = ["VCC", "GND", "TX", "RX"]
h2 = (len(gps_names) - 1) * pitch + 2*pitch
y0b = (len(gps_names) - 1) * pitch / 2
body += symbol_header("GPS_GY-GPS6MV2", "U", "GPS_GY-GPS6MV2", "GPS_GY-GPS6MV2", 15.24, h2)
for i, nm in enumerate(gps_names):
    body += pin(nm, i + 1, -7.62 - 5.08, round(y0b - i*pitch, 2), 0, length=5.08)
body += "\t\t)\n\t\t(embedded_fonts no)\n\t)\n"

# ---------------------------------------------------------------------------
# U3: L9110S_Module -- 4 pinos de controle (VCC, GND, A-IA, A-IB) a esquerda,
# 2 pinos de saida de motor (MOTOR_A1, MOTOR_A2) a direita
# ---------------------------------------------------------------------------
ctrl_names = ["VCC", "GND", "A-IA", "A-IB"]
out_names = ["MOTOR_A1", "MOTOR_A2"]
h3 = max(len(ctrl_names), len(out_names)) * pitch + 2*pitch
y0c = (len(ctrl_names) - 1) * pitch / 2
y0o = (len(out_names) - 1) * pitch / 2
body += symbol_header("L9110S_Module", "U", "L9110S_Module", "L9110S_Module", 20.32, h3)
for i, nm in enumerate(ctrl_names):
    body += pin(nm, i + 1, -10.16 - 5.08, round(y0c - i*pitch, 2), 0, length=5.08)
for i, nm in enumerate(out_names):
    body += pin(nm, i + 5, 10.16 + 5.08, round(y0o - i*pitch, 2), 180, length=5.08)
body += "\t\t)\n\t\t(embedded_fonts no)\n\t)\n"

body += ")\n"
with open(OUT, "w") as f:
    f.write(body)
print("escrito:", OUT, len(body), "bytes")
