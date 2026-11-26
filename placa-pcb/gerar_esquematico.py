#!/usr/bin/env python3
"""Gera minitorre.kicad_sch: copia os simbolos usados para lib_symbols,
instancia os componentes, e liga cada pino usado a um toco de fio + global_label
com o nome da rede (pinos nao usados levam no_connect)."""
import uuid, os
from sexp_utils import extract_symbol_block, prefix_lib_name

D = os.path.dirname(__file__)
ROOT_UUID = "5f234e6e-0000-0000-0000-000000000000"  # mesmo do kicad_pro "sheets"


def u():
    return str(uuid.uuid4())


# ---------------------------------------------------------------------------
# 1) lib_symbols: copia os 3 simbolos do projeto + 4 simbolos de biblioteca padrao
# ---------------------------------------------------------------------------
proj_sym_text = open(f"{D}/minitorre.kicad_sym").read()
esp32_blk = extract_symbol_block(proj_sym_text, "ESP32_DevKitV1_30P")
esp32_blk = prefix_lib_name(esp32_blk, "ESP32_DevKitV1_30P", "minitorre")
gps_blk = extract_symbol_block(proj_sym_text, "GPS_GY-GPS6MV2")
gps_blk = prefix_lib_name(gps_blk, "GPS_GY-GPS6MV2", "minitorre")
l9110_blk = extract_symbol_block(proj_sym_text, "L9110S_Module")
l9110_blk = prefix_lib_name(l9110_blk, "L9110S_Module", "minitorre")

device_text = open("/usr/share/kicad/symbols/Device.kicad_sym").read()
r_blk = prefix_lib_name(extract_symbol_block(device_text, "R"), "R", "Device")
c_blk = prefix_lib_name(extract_symbol_block(device_text, "C"), "C", "Device")

conn_text = open("/usr/share/kicad/symbols/Connector.kicad_sym").read()
tp_blk = prefix_lib_name(extract_symbol_block(conn_text, "TestPoint"), "TestPoint", "Connector")

conngen_text = open("/usr/share/kicad/symbols/Connector_Generic.kicad_sym").read()
conn02_blk = prefix_lib_name(extract_symbol_block(conngen_text, "Conn_01x02"), "Conn_01x02", "Connector_Generic")

lib_symbols = "\t(lib_symbols\n"
for blk in [esp32_blk, gps_blk, l9110_blk, r_blk, c_blk, tp_blk, conn02_blk]:
    lib_symbols += "\t\t" + blk.replace("\n", "\n\t\t") + "\n"
lib_symbols += "\t)\n"

# ---------------------------------------------------------------------------
# 2) Pinagem simbolica (numero de pino -> nome) pros componentes do projeto,
#    pra eu poder saber o (at x y angle) de cada pino na hora de desenhar o
#    toco de fio (precisa bater com o que foi gerado em gerar_simbolos.py).
# ---------------------------------------------------------------------------
PITCH = 2.54
N = 15
y0 = (N - 1) * PITCH / 2
ESP32_LEFT = ["EN","3V3","GPIO36","GPIO39","GPIO34","GPIO35","GND",
              "GPIO32","GPIO33","GPIO16_RX2","GPIO17_TX2","GPIO25","GPIO26","GPIO27","GPIO14"]
ESP32_RIGHT = ["GPIO23","GPIO22","VIN_5V","GPIO21","GPIO5","GND2","GPIO4",
               "GPIO15","GPIO18","GPIO19","GPIO13","GPIO12","GPIO9","GPIO10","GPIO0"]
esp32_pin_pos = {}
for i, nm in enumerate(ESP32_LEFT):
    esp32_pin_pos[i + 1] = (-10.16 - 5.08, round(y0 - i * PITCH, 2), 0)  # ponta do pino, aponta p/ -X
for i, nm in enumerate(ESP32_RIGHT):
    esp32_pin_pos[i + 16] = (10.16 + 5.08, round(y0 - i * PITCH, 2), 180)  # ponta do pino, aponta p/ +X

GPS_NAMES = ["VCC", "GND", "TX", "RX"]
y0b = (len(GPS_NAMES) - 1) * PITCH / 2
gps_pin_pos = {i + 1: (-7.62 - 5.08, round(y0b - i * PITCH, 2), 0) for i in range(len(GPS_NAMES))}

L9110_CTRL = ["VCC", "GND", "A-IA", "A-IB"]
L9110_OUT = ["MOTOR_A1", "MOTOR_A2"]
y0c = (len(L9110_CTRL) - 1) * PITCH / 2
y0o = (len(L9110_OUT) - 1) * PITCH / 2
l9110_pin_pos = {i + 1: (-10.16 - 5.08, round(y0c - i * PITCH, 2), 0) for i in range(len(L9110_CTRL))}
l9110_pin_pos.update({i + 5: (10.16 + 5.08, round(y0o - i * PITCH, 2), 180) for i in range(len(L9110_OUT))})

# R/C: Device:R e Device:C tem pino 1 em cima (0,3.81) e pino 2 embaixo (0,-3.81), corpo vertical.
# Vou desenhar R1 e C1 deitados (rotacionados 90) na instancia, entao calculo a posicao do
# pino ja rotacionada manualmente ao montar cada componente (ver monta_rc abaixo).

print("pinagem OK, construindo instancias...")

# ---------------------------------------------------------------------------
# 3) Helpers p/ desenhar simbolo + fio + global_label + no_connect
# ---------------------------------------------------------------------------
sch_items = []  # lista de strings sexp (symbol instances, wires, labels, no_connects)


def add_component(lib_id, ref, value, footprint, at_x, at_y, rot, pin_count, extra_fields=""):
    sid = u()
    pins_sexp = "".join(f'\t\t(pin "{i+1}" (uuid "{u()}"))\n' for i in range(pin_count))
    txt = f'''\t(symbol
\t\t(lib_id "{lib_id}")
\t\t(at {at_x} {at_y} {rot})
\t\t(unit 1)
\t\t(exclude_from_sim no)
\t\t(in_bom yes)
\t\t(on_board yes)
\t\t(dnp no)
\t\t(uuid "{sid}")
\t\t(property "Reference" "{ref}" (at {at_x} {at_y - 8} 0) (effects (font (size 1.27 1.27))))
\t\t(property "Value" "{value}" (at {at_x} {at_y - 6.5} 0) (effects (font (size 1.27 1.27))))
\t\t(property "Footprint" "{footprint}" (at {at_x} {at_y} 0) (effects (font (size 1.27 1.27)) (hide yes)))
\t\t(property "Datasheet" "~" (at {at_x} {at_y} 0) (effects (font (size 1.27 1.27)) (hide yes)))
{pins_sexp}\t\t(instances
\t\t\t(project "minitorre"
\t\t\t\t(path "/{ROOT_UUID}"
\t\t\t\t\t(reference "{ref}") (unit 1)
\t\t\t\t)
\t\t\t)
\t\t)
\t)
'''
    sch_items.append(txt)
    return sid


def _cos(a):
    return {0: 1, 90: 0, 180: -1, 270: 0}[a % 360]


def _sin(a):
    return {0: 0, 90: 1, 180: 0, 270: -1}[a % 360]


def rot_point(px, py, rot):
    """Rotacao exata (so multiplos de 90 graus sao usados neste projeto) --
    evita ruido de ponto flutuante de math.sin/cos que tirava pontos da grade
    de conexao (1.27mm) e quebrava o ERC (endpoint_off_grid).

    IMPORTANTE: o KiCad inverte o sinal do Y local do pino ao posicionar a
    instancia no esquematico (confirmado empiricamente com um teste minimo:
    um pino definido em local (0,+5) com a instancia em rot=0 acaba ligado
    fisicamente em y = instancia_y - 5, nao + 5). Por isso py entra negado
    aqui antes de aplicar a rotacao da instancia."""
    py = -py
    rot = rot % 360
    c, s = _cos(rot), _sin(rot)
    return (round(px * c - py * s, 4), round(px * s + py * c, 4))


def add_net_stub(comp_x, comp_y, comp_rot, pin_local_x, pin_local_y, pin_local_angle, net_name):
    """Pino em (comp_x+pin_local_x', comp_y+pin_local_y') (ja rotacionado pelo
    comp_rot) ganha um toco de fio de 2.54mm na direcao do pino + global_label."""
    dx, dy = rot_point(pin_local_x, pin_local_y, comp_rot)
    px, py = round(comp_x + dx, 2), round(comp_y + dy, 2)
    ang = (pin_local_angle + comp_rot + 180) % 360  # sentido PRA FORA do corpo (oposto ao rot do pino)
    ex, ey = round(px + 2.54 * _cos(ang), 2), round(py - 2.54 * _sin(ang), 2)
    wire = f'''\t(wire
\t\t(pts (xy {px} {py}) (xy {ex} {ey}))
\t\t(stroke (width 0) (type default))
\t\t(uuid "{u()}")
\t)
'''
    label_rot = 0 if ang in (0, 180) else 90
    # label deve "apontar" na mesma direcao que o fio sai: se o pino aponta p/
    # +X (ang=0) o rotulo fica a direita do texto ancorado na ponta do fio.
    just = "left" if (0 <= ang < 90 or 270 < ang <= 360) else "right"
    label = f'''\t(global_label "{net_name}"
\t\t(shape bidirectional)
\t\t(at {ex} {ey} {label_rot})
\t\t(fields_autoplaced yes)
\t\t(effects (font (size 1.27 1.27)) (justify {just}))
\t\t(uuid "{u()}")
\t)
'''
    sch_items.append(wire)
    sch_items.append(label)


def add_no_connect(comp_x, comp_y, comp_rot, pin_local_x, pin_local_y):
    dx, dy = rot_point(pin_local_x, pin_local_y, comp_rot)
    px, py = round(comp_x + dx, 2), round(comp_y + dy, 2)
    sch_items.append(f'\t(no_connect (at {px} {py}) (uuid "{u()}"))\n')


# ---------------------------------------------------------------------------
# 4) Instancia os componentes (posicoes em mm, so para leiaute do esquematico)
# ---------------------------------------------------------------------------
G = 1.27  # grade de conexao do esquematico -- toda posicao usada e multipla disso


def grid(n):
    return round(n * G, 2)


U1 = (grid(70), grid(85), 0)
U2 = (grid(30), grid(45), 0)
U3 = (grid(125), grid(45), 0)
R1 = (grid(150), grid(85), 0)
C1 = (grid(150), grid(100), 0)
JANT = (grid(170), grid(92), 0)
TP_BASE = (grid(185), grid(45))

add_component("minitorre:ESP32_DevKitV1_30P", "U1", "ESP32_DevKitV1_30P", "minitorre:ESP32_DevKitV1_30P", *U1, 30)
add_component("minitorre:GPS_GY-GPS6MV2", "U2", "GY-GPS6MV2", "minitorre:GPS_GY-GPS6MV2", *U2, 4)
add_component("minitorre:L9110S_Module", "U3", "L9110S", "minitorre:L9110S_Module", *U3, 6)
add_component("Device:R", "R1", "20R 1W", "Resistor_THT:R_Axial_DIN0414_L11.9mm_D4.5mm_P15.24mm_Horizontal", *R1, 2)
add_component("Device:C", "C1", "22nF 400V", "minitorre:C_Film_22nF_400V_P15.00mm", *C1, 2)
add_component("Connector_Generic:Conn_01x02", "J_ANT", "J_ANT",
               "TerminalBlock_Phoenix:TerminalBlock_Phoenix_MKDS-1,5-2-5.08_1x02_P5.08mm_Horizontal", *JANT, 2)
for i, name in enumerate(["TP1_5V", "TP2_3V3", "TP3_GND", "TP4_ANT_A", "TP5_ANT_B"]):
    add_component("Connector:TestPoint", f"TP{i+1}", name,
                   "TestPoint:TestPoint_THTPad_D1.5mm_Drill0.7mm",
                   TP_BASE[0], TP_BASE[1] + i * grid(10), 0, 1)

# ---------------------------------------------------------------------------
# 5) Liga os pinos usados (fio + global_label) e marca os nao usados (no_connect)
# ---------------------------------------------------------------------------
# U1 (ESP32): so os pinos usados ganham rede, o resto no_connect
ESP32_NETS = {
    2: "3V3", 7: "GND", 10: "GPIO16_RX2", 11: "GPIO17_TX2",
    18: "VIN_5V", 21: "GND", 24: "GPIO18", 25: "GPIO19",
}
for pin_num, (lx, ly, ang) in esp32_pin_pos.items():
    if pin_num in ESP32_NETS:
        add_net_stub(*U1, lx, ly, ang, ESP32_NETS[pin_num])
    else:
        add_no_connect(*U1, lx, ly)

# U2 (GPS): VCC->VIN_5V, GND->GND, TX->GPIO16_RX2, RX->GPIO17_TX2
GPS_NETS = {1: "VIN_5V", 2: "GND", 3: "GPIO16_RX2", 4: "GPIO17_TX2"}
for pin_num, (lx, ly, ang) in gps_pin_pos.items():
    add_net_stub(*U2, lx, ly, ang, GPS_NETS[pin_num])

# U3 (L9110S): VCC->VIN_5V, GND->GND, A-IA->GPIO18, A-IB->GPIO19,
#              MOTOR_A1->MOTOR_A1 (no intermediario antes do R1), MOTOR_A2->ANT_B
L9110_NETS = {1: "VIN_5V", 2: "GND", 3: "GPIO18", 4: "GPIO19", 5: "MOTOR_A1", 6: "ANT_B"}
for pin_num, (lx, ly, ang) in l9110_pin_pos.items():
    add_net_stub(*U3, lx, ly, ang, L9110_NETS[pin_num])

# R1 (Device:R, corpo vertical nativo): pino1 em (0,3.81) -> MOTOR_A1, pino2 em (0,-3.81) -> ANT_A
add_net_stub(*R1, 0, 3.81, 270, "MOTOR_A1")
add_net_stub(*R1, 0, -3.81, 90, "ANT_A")

# C1 (Device:C, corpo vertical nativo): pino1 em (0,3.81) -> ANT_A, pino2 em (0,-3.81) -> ANT_B
add_net_stub(*C1, 0, 3.81, 270, "ANT_A")
add_net_stub(*C1, 0, -3.81, 90, "ANT_B")

# J_ANT (Connector_Generic:Conn_01x02 real: pino1 em (-5.08,0,0), pino2 em (-5.08,+2.54,0))
add_net_stub(*JANT, -5.08, 0, 0, "ANT_A")
add_net_stub(*JANT, -5.08, -2.54, 0, "ANT_B")

# TPs (Connector:TestPoint real: pino 1 em (0,0), rot 90)
TP_NETS = ["VIN_5V", "3V3", "GND", "ANT_A", "ANT_B"]
for i, net in enumerate(TP_NETS):
    tp_x, tp_y = TP_BASE[0], TP_BASE[1] + i * grid(10)
    add_net_stub(tp_x, tp_y, 0, 0, 0, 90, net)

# ---------------------------------------------------------------------------
# 6) Monta o arquivo final
# ---------------------------------------------------------------------------
sheet_instances = f'''\t(sheet_instances
\t\t(path "/" (page "1"))
\t)
'''

out = f'''(kicad_sch
\t(version 20250114)
\t(generator "minitorre-gerar_kicad")
\t(generator_version "9.0")
\t(uuid "{ROOT_UUID}")
\t(paper "A3")
{lib_symbols}'''
for item in sch_items:
    out += item
out += sheet_instances
out += ")\n"

with open(f"{D}/minitorre.kicad_sch", "w") as f:
    f.write(out)
print("escrito minitorre.kicad_sch,", len(out), "bytes,", len(sch_items), "itens")
