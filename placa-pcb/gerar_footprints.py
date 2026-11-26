#!/usr/bin/env python3
"""Gera os footprints customizados do projeto (minitorre.pretty/).
Fonte das medidas: README.md, docs/esquema_ligacao.md e as medidas físicas
já tiradas neste repositório para o ESP32 DevKit V1 (30 pinos), GPS GY-GPS6MV2
e L9110S durante o projeto da torre 3D (ver tower/ e o histórico do projeto).
"""
import os

OUT = os.path.join(os.path.dirname(__file__), "minitorre.pretty")
os.makedirs(OUT, exist_ok=True)

PAD_TMPL = '''\t(pad "{num}" thru_hole {shape}
\t\t(at {x} {y})
\t\t(size 1.7 1.7)
\t\t(drill 1)
\t\t(layers "*.Cu" "*.Mask")
\t\t(remove_unused_layers no)
\t)
'''

def header(name, descr, tags, value_y):
    # Referencia sempre do lado OPOSTO do corpo em relacao ao Value (fora do
    # contorno dos dois lados) -- evita o texto da serigrafia ficar perto de
    # pads de modulos com corpo pequeno/pads proximos da borda (ex.: GPS).
    ref_y = -value_y
    return f'''(footprint "{name}"
\t(version 20241229)
\t(generator "minitorre-gerar_kicad")
\t(layer "F.Cu")
\t(descr "{descr}")
\t(tags "{tags}")
\t(property "Reference" "REF**"
\t\t(at 0 {ref_y} 0)
\t\t(layer "F.SilkS")
\t\t(effects (font (size 1 1) (thickness 0.15)))
\t)
\t(property "Value" "{name}"
\t\t(at 0 {value_y} 0)
\t\t(layer "F.Fab")
\t\t(effects (font (size 1 1) (thickness 0.15)))
\t)
\t(attr through_hole)
'''

def fab_rect(x0, y0, x1, y1, layer="F.Fab", width=0.1):
    return (f'\t(fp_rect\n\t\t(start {x0} {y0})\n\t\t(end {x1} {y1})\n'
            f'\t\t(stroke (width {width}) (type solid))\n\t\t(fill none)\n\t\t(layer "{layer}")\n\t)\n')

def pads_row(start_num, n, x, y0, pitch, pin1_rect=False):
    s = ""
    for i in range(n):
        shape = "rect" if (pin1_rect and i == 0) else "circle"
        s += PAD_TMPL.format(num=start_num + i, shape=shape, x=x, y=round(y0 + i * pitch, 2))
    return s

def pads_col(start_num, n, x0, y, pitch, pin1_rect=False):
    """Fileira de pinos correndo ao longo de X (linha horizontal), em vez de Y."""
    s = ""
    for i in range(n):
        shape = "rect" if (pin1_rect and i == 0) else "circle"
        s += PAD_TMPL.format(num=start_num + i, shape=shape, x=round(x0 + i * pitch, 2), y=y)
    return s

# ---------------------------------------------------------------------------
# ESP32 DevKit V1 (30 pinos): corpo 50 x 28mm, 2 fileiras de 15 pinos a 2.54mm
# (fileiras correndo ao longo do eixo de 50mm), espaçadas 25.4mm entre si no
# eixo de 28mm (medidas tiradas fisicamente no projeto).
# Pino 1 = EN (fileira de cima); pino 16 = GPIO23 (fileira de baixo).
# ---------------------------------------------------------------------------
ROW_PITCH = 2.54
ROW_SPACING = 25.4
N_ROW = 15
row_len = (N_ROW - 1) * ROW_PITCH  # 35.56mm
x0 = -row_len / 2
body_w, body_h = 50.0, 28.0

fp = header("ESP32_DevKitV1_30P",
            "ESP32 DevKit V1, 30 pinos, 2 filas de headers femea 2.54mm, 25.4mm entre filas",
            "ESP32 DevKit V1 30 pin header module",
            body_h / 2 + 2)
fp += fab_rect(-body_w/2, -body_h/2, body_w/2, body_h/2)
fp += pads_col(1, N_ROW, x0, -ROW_SPACING/2, ROW_PITCH, pin1_rect=True)
fp += pads_col(16, N_ROW, x0, ROW_SPACING/2, ROW_PITCH, pin1_rect=False)
fp += ")\n"
with open(f"{OUT}/ESP32_DevKitV1_30P.kicad_mod", "w") as f:
    f.write(fp)

# ---------------------------------------------------------------------------
# GPS GY-GPS6MV2 (u-blox NEO-6M): header 1x4 2.54mm (VCC,GND,TX,RX).
# Corpo da placa ~35.9 x 26.1mm (medido fisicamente no projeto).
# ---------------------------------------------------------------------------
fp = header("GPS_GY-GPS6MV2",
            "Modulo GPS GY-GPS6MV2 (u-blox NEO-6M), header 1x4 2.54mm VCC/GND/TX/RX",
            "GPS NEO-6M module 4 pin header",
            26.1/2 + 2)
fp += fab_rect(-35.9/2, -26.1/2, 35.9/2, 26.1/2)
fp += pads_row(1, 4, 0, -1.5*ROW_PITCH, ROW_PITCH, pin1_rect=True)
fp += ")\n"
with open(f"{OUT}/GPS_GY-GPS6MV2.kicad_mod", "w") as f:
    f.write(fp)

# ---------------------------------------------------------------------------
# L9110S: header de controle 1x4 2.54mm (VCC,GND,A-IA,A-IB) + saida motor
# 1x2 2.54mm (MOTOR_A+, MOTOR_A-). Corpo do modulo ~29 x 23mm (medido no projeto).
# As duas fileiras ficam em lados opostos do corpo (layout real do modulo).
# ---------------------------------------------------------------------------
body_w2, body_h2 = 29.0, 23.0
fp = header("L9110S_Module",
            "Ponte H L9110S, header controle 1x4 2.54mm + saida motor 1x2 2.54mm",
            "L9110S H-bridge module 4+2 pin header",
            body_h2/2 + 2)
fp += fab_rect(-body_w2/2, -body_h2/2, body_w2/2, body_h2/2)
# controle: pinos 1-4 (VCC,GND,A-IA,A-IB) na borda esquerda, verticais
fp += pads_row(1, 4, -body_w2/2 + 2, -1.5*ROW_PITCH, ROW_PITCH, pin1_rect=True)
# motor: pinos 5-6 (MOTOR_A+, MOTOR_A-) na borda direita
fp += pads_row(5, 2, body_w2/2 - 2, -0.5*ROW_PITCH, ROW_PITCH, pin1_rect=False)
fp += ")\n"
with open(f"{OUT}/L9110S_Module.kicad_mod", "w") as f:
    f.write(fp)

# ---------------------------------------------------------------------------
# C1: capacitor de polipropileno 22nF/400V, THT, passo 15mm (pedido explicito).
# ---------------------------------------------------------------------------
fp = header("C_Film_22nF_400V_P15.00mm",
            "Capacitor de polipropileno 22nF 400V, THT radial, passo 15mm",
            "capacitor film THT radial pitch 15mm",
            6)
fp += fab_rect(-15/2 - 2, -4, 15/2 + 2, 4)
fp += PAD_TMPL.format(num=1, shape="rect", x=-7.5, y=0)
fp += PAD_TMPL.format(num=2, shape="circle", x=7.5, y=0)
fp += ")\n"
with open(f"{OUT}/C_Film_22nF_400V_P15.00mm.kicad_mod", "w") as f:
    f.write(fp)

print("footprints gerados em", OUT)
for f in sorted(os.listdir(OUT)):
    print(" -", f)
