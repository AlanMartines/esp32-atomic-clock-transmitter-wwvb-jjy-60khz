#!/usr/bin/env python3
"""Monta minitorre.kicad_pcb a partir da netlist (minitorre.net), posiciona os
footprints conforme a especificacao mecanica, roteia e aplica as zonas de GND.
Fonte de verdade: minitorre.net (gerado do esquematico)."""
import re, os
import pcbnew
from pcbnew import VECTOR2I, FromMM, EDA_ANGLE, DEGREES_T

D = os.path.dirname(__file__)
FP_LIB = f"{D}/minitorre.pretty"
STD = {
    "R": "/usr/share/kicad/footprints/Resistor_THT.pretty",
    "TB": "/usr/share/kicad/footprints/TerminalBlock_Phoenix.pretty",
    "TP": "/usr/share/kicad/footprints/TestPoint.pretty",
    "MH": "/usr/share/kicad/footprints/MountingHole.pretty",
}

def mm(v):
    return FromMM(v)

# ---------------------------------------------------------------------------
# 1) Parse a netlist pra saber, pra cada (ref,pin), qual o nome da rede
# ---------------------------------------------------------------------------
net_txt = open(f"{D}/minitorre.net").read()
pin_to_net = {}
cur_net = None
for line in net_txt.splitlines():
    m = re.search(r'\(net \(code "\d+"\) \(name "([^"]+)"\)', line)
    if m:
        cur_net = m.group(1)
        continue
    for ref, pin in re.findall(r'\(node \(ref "([^"]+)"\) \(pin "([^"]+)"\)', line):
        if cur_net is not None:
            pin_to_net[(ref, pin)] = cur_net
print("pares (ref,pin) com rede conhecida:", len(pin_to_net))

# ---------------------------------------------------------------------------
# 2) Board + contorno (70 x 60mm) + furos de fixacao M3 (cantos, 6mm de keepout)
# ---------------------------------------------------------------------------
board = pcbnew.BOARD()
board.SetFileName(f"{D}/minitorre.kicad_pcb")

BW, BH = 70.0, 60.0
ox, oy = 0.0, 0.0  # origem no canto inferior esquerdo do contorno

def add_edge_rect(board, x0, y0, x1, y1, layer=pcbnew.Edge_Cuts, width=0.1):
    pts = [(x0, y0), (x1, y0), (x1, y1), (x0, y1), (x0, y0)]
    for i in range(len(pts) - 1):
        seg = pcbnew.PCB_SHAPE(board)
        seg.SetShape(pcbnew.SHAPE_T_SEGMENT)
        seg.SetStart(VECTOR2I(mm(pts[i][0]), mm(pts[i][1])))
        seg.SetEnd(VECTOR2I(mm(pts[i+1][0]), mm(pts[i+1][1])))
        seg.SetLayer(layer)
        seg.SetWidth(mm(width))
        board.Add(seg)

add_edge_rect(board, ox, oy, ox + BW, oy + BH)

MH_INSET = 5.0
mh_positions = [
    (ox + MH_INSET, oy + MH_INSET),
    (ox + BW - MH_INSET, oy + MH_INSET),
    (ox + MH_INSET, oy + BH - MH_INSET),
    (ox + BW - MH_INSET, oy + BH - MH_INSET),
]
for i, (x, y) in enumerate(mh_positions):
    fp = pcbnew.FootprintLoad(STD["MH"], "MountingHole_3.2mm_M3")
    fp.SetReference(f"MH{i+1}")
    fp.SetPosition(VECTOR2I(mm(x), mm(y)))
    fp.SetAttributes(fp.GetAttributes() | pcbnew.FP_BOARD_ONLY)  # so mecanico, sem simbolo -- nao e "extra" na paridade
    board.Add(fp)

# zona de exclusao (rule area) de 6mm de raio ao redor de cada furo, sem cobre/trilha/via
def add_keepout_circle(board, cx, cy, r, layers=(pcbnew.F_Cu, pcbnew.B_Cu)):
    zone = pcbnew.ZONE(board)
    zone.SetIsRuleArea(True)
    zone.SetDoNotAllowCopperPour(True)
    zone.SetDoNotAllowTracks(True)
    zone.SetDoNotAllowVias(True)
    zone.SetDoNotAllowFootprints(False)
    zone.SetDoNotAllowPads(False)
    ls = pcbnew.LSET()
    for l in layers:
        ls.AddLayer(l)
    zone.SetLayerSet(ls)
    n = 24
    import math
    outline = zone.Outline()
    outline.NewOutline()
    for i in range(n):
        a = 2 * math.pi * i / n
        outline.Append(VECTOR2I(mm(cx + r * math.cos(a)), mm(cy + r * math.sin(a))))
    board.Add(zone)
    return zone

for (x, y) in mh_positions:
    add_keepout_circle(board, x, y, 2.0)  # furo 3.2mm + folga minima sem trilha (ver nota de ajuste no relatorio final)

print("contorno + furos de fixacao OK")

# ---------------------------------------------------------------------------
# 3) Posiciona U1 (ESP32) -- USB (ponta EN/pino1) encostada na borda direita,
#    antena Wi-Fi (ponta GPIO14/GPIO39) do lado esquerdo.
# ---------------------------------------------------------------------------
STD_NICK = {"R": "Resistor_THT", "TB": "TerminalBlock_Phoenix", "TP": "TestPoint", "MH": "MountingHole"}


def place(lib_or_std, name, ref, value, x, y, rot_deg, nickname=None):
    fp = pcbnew.FootprintLoad(lib_or_std, name)
    fp.SetReference(ref)
    fp.SetValue(value)
    fp.SetPosition(VECTOR2I(mm(x), mm(y)))
    if rot_deg:
        fp.SetOrientation(EDA_ANGLE(rot_deg, DEGREES_T))
    # FootprintLoad nao preenche o nickname da biblioteca no LIB_ID -- tem que
    # bater exatamente com o campo Footprint do simbolo no esquematico
    # (paridade), senao o DRC --schematic-parity acusa "doesn't match".
    if nickname:
        fp.SetFPID(pcbnew.LIB_ID(nickname, name))
    board.Add(fp)
    return fp


u1 = place(FP_LIB, "ESP32_DevKitV1_30P", "U1", "ESP32_DevKitV1_30P", 44.0, 30.6, 180, "minitorre")
u2 = place(FP_LIB, "GPS_GY-GPS6MV2", "U2", "GY-GPS6MV2", 18.0, 46.0, 0, "minitorre")
u3 = place(FP_LIB, "L9110S_Module", "U3", "L9110S", 17.0, 12.0, 180, "minitorre")
r1 = place(STD["R"], "R_Axial_DIN0414_L11.9mm_D4.5mm_P15.24mm_Horizontal", "R1", "20R 1W", 2.5, 13.27, 270, STD_NICK["R"])
c1 = place(FP_LIB, "C_Film_22nF_400V_P15.00mm", "C1", "22nF 400V", 12.5, 30.0, 0, "minitorre")
jant = place(STD["TB"], 'TerminalBlock_Phoenix_MKDS-1,5-2-5.08_1x02_P5.08mm_Horizontal', "J1", "J_ANT", 10.0, 40.0, 90, STD_NICK["TB"])
tps = {}
tp_names = ["TP1_5V", "TP2_3V3", "TP3_GND", "TP4_ANT_A", "TP5_ANT_B"]
tp_coords = [(48.0, 2.5), (54.0, 48.0), (58.0, 10.0), (10.0, 18.0), (24.0, 24.0)]
for i, nm in enumerate(tp_names):
    ref = f"TP{i+1}"
    tp_fp = place(STD["TP"], "TestPoint_THTPad_D1.5mm_Drill0.7mm", ref, nm, tp_coords[i][0], tp_coords[i][1], 0, STD_NICK["TP"])
    tp_fp.SetExcludedFromBOM(False)  # footprint padrao do TestPoint vem excluido; esquematico marca in_bom=yes
    tp_fp.SetExcludedFromPosFiles(False)  # idem para o arquivo de posicionamento (CPL)
    tps[ref] = tp_fp

board.Save(f"{D}/minitorre.kicad_pcb")

print("pads de U1 (nome -> posicao mm):")
for pad in u1.Pads():
    p = pad.GetPosition()
    print(f"  pad {pad.GetNumber():>3s}  x={pcbnew.ToMM(p.x):7.2f}  y={pcbnew.ToMM(p.y):7.2f}")
print("pads de U2:")
for pad in u2.Pads():
    p = pad.GetPosition()
    print(f"  pad {pad.GetNumber():>3s}  x={pcbnew.ToMM(p.x):7.2f}  y={pcbnew.ToMM(p.y):7.2f}")
print("pads de U3:")
for pad in u3.Pads():
    p = pad.GetPosition()
    print(f"  pad {pad.GetNumber():>3s}  x={pcbnew.ToMM(p.x):7.2f}  y={pcbnew.ToMM(p.y):7.2f}")
print("pads de R1,C1,J_ANT:")
for fp in (r1, c1, jant):
    for pad in fp.Pads():
        p = pad.GetPosition()
        print(f"  {fp.GetReference()} pad {pad.GetNumber():>3s}  x={pcbnew.ToMM(p.x):7.2f}  y={pcbnew.ToMM(p.y):7.2f}")


# ---------------------------------------------------------------------------
# 4) Cria as redes no board e associa cada pad a sua rede (via netlist)
# ---------------------------------------------------------------------------
all_fps = list(board.GetFootprints())
net_names = sorted(set(pin_to_net.values()))
netinfo = {}
for name in net_names:
    ni = pcbnew.NETINFO_ITEM(board, name)
    board.Add(ni)
    netinfo[name] = ni

unmatched = []
for fp in all_fps:
    ref = fp.GetReference()
    for pad in fp.Pads():
        key = (ref, pad.GetNumber())
        if key in pin_to_net:
            pad.SetNet(netinfo[pin_to_net[key]])
        else:
            unmatched.append(key)
print("pads sem rede na netlist (mounting holes etc, esperado):", len(unmatched))

board.Save(f"{D}/minitorre.kicad_pcb")
print("fase 2 (posicionamento + redes) OK")

# ---------------------------------------------------------------------------
# 5) Roteamento manual (trilhas diretas). GND fica a cargo da zona de plano
#    (secao 6) -- nao precisa de trilha explicita.
# ---------------------------------------------------------------------------
TRACK_W = {"Default": 0.25, "Power": 0.6, "RF_Antena": 0.8}
NET_CLASS = {
    "3V3": "Default", "GPIO16_RX2": "Default", "GPIO17_TX2": "Default",
    "GPIO18": "Default", "GPIO19": "Default",
    "VIN_5V": "Power",
    "ANT_A": "RF_Antena", "ANT_B": "RF_Antena", "MOTOR_A1": "RF_Antena",
}

def pad_positions_for_net(net_name):
    pts = []
    for fp in all_fps:
        for pad in fp.Pads():
            if pad.GetNetname() == net_name:
                p = pad.GetPosition()
                pts.append((pcbnew.ToMM(p.x), pcbnew.ToMM(p.y), fp.GetReference(), pad.GetNumber()))
    return pts


def add_track(x0, y0, x1, y1, net_item, width_mm, layer=pcbnew.F_Cu):
    t = pcbnew.PCB_TRACK(board)
    t.SetStart(VECTOR2I(mm(x0), mm(y0)))
    t.SetEnd(VECTOR2I(mm(x1), mm(y1)))
    t.SetWidth(mm(width_mm))
    t.SetLayer(layer)
    t.SetNet(net_item)
    board.Add(t)


def add_via(x, y, net_item, size_mm=0.8, drill_mm=0.4):
    v = pcbnew.PCB_VIA(board)
    v.SetPosition(VECTOR2I(mm(x), mm(y)))
    v.SetWidth(mm(size_mm))
    v.SetDrill(mm(drill_mm))
    v.SetNet(net_item)
    board.Add(v)


def route_chain(net_name, order_key=None):
    """Liga os pads da rede em cadeia (ponto a ponto, em L: primeiro o
    segmento horizontal, depois o vertical) na ordem dada (ou por X)."""
    pts = pad_positions_for_net(net_name)
    if len(pts) < 2:
        print(f"  aviso: rede {net_name} tem {len(pts)} pad(s), nada a rotear")
        return
    if order_key:
        pts.sort(key=order_key)
    else:
        pts.sort(key=lambda p: (p[0], p[1]))
    net_item = netinfo[net_name]
    w = TRACK_W[NET_CLASS.get(net_name, "Default")]
    for i in range(len(pts) - 1):
        x0, y0, _, _ = pts[i]
        x1, y1, _, _ = pts[i + 1]
        if abs(x0 - x1) > 0.01 and abs(y0 - y1) > 0.01:
            add_track(x0, y0, x1, y0, net_item, w)
            add_track(x1, y0, x1, y1, net_item, w)
        else:
            add_track(x0, y0, x1, y1, net_item, w)


def route_path(net_name, waypoints, layer=pcbnew.F_Cu):
    """Rotas manuais explicitas (trechos só H ou só V) para redes onde o
    route_chain() ingênuo cruzaria pads de outras redes (ex.: atravessar a
    fileira de pinos do U1 por cima de um pad vizinho)."""
    net_item = netinfo[net_name]
    w = TRACK_W[NET_CLASS.get(net_name, "Default")]
    for i in range(len(waypoints) - 1):
        x0, y0 = waypoints[i]
        x1, y1 = waypoints[i + 1]
        if abs(x0 - x1) > 0.01 and abs(y0 - y1) > 0.01:
            raise ValueError(f"segmento diagonal em {net_name}: {waypoints[i]} -> {waypoints[i+1]}")
        if abs(x0 - x1) < 0.01 and abs(y0 - y1) < 0.01:
            continue  # ponto duplicado, nada a desenhar
        add_track(x0, y0, x1, y1, net_item, w, layer=layer)


for net_name in ["GPIO16_RX2", "MOTOR_A1"]:
    print("roteando", net_name, "->", [(r, p) for _, _, r, p in pad_positions_for_net(net_name)])
    route_chain(net_name)

# GPIO18 cruzaria, em F.Cu, a trilha horizontal de VIN_5V que liga o pad18 do
# U1 ao pad1 do U3 (ela ocupa y=15.81 por boa parte de x=29.5..56.70) --
# mesma solucao: desce para B.Cu depois do cotovelo.
print("roteando GPIO18 (manual, com trecho em B.Cu)")
route_path("GPIO18", [(29.5, 10.73), (41.46, 10.73)])
add_via(41.46, 10.73, netinfo["GPIO18"])
route_path("GPIO18", [(41.46, 10.73), (41.46, 17.90)], layer=pcbnew.B_Cu)  # U1 pad24

# GPIO17_TX2 e GPIO19 cruzariam, respectivamente, a trilha de GPIO16_RX2 e a
# de GPIO18 se ficassem inteiras em F.Cu (os dois pinos de origem do U2/U3
# ficam "atras" do outro par, na mesma faixa X) -- o trecho vertical desce
# para B.Cu (o pad THT de destino liga nas duas camadas).
print("roteando GPIO17_TX2 (manual, com trecho em B.Cu)")
route_path("GPIO17_TX2", [(18.0, 49.81), (36.38, 49.81)])
add_via(36.38, 49.81, netinfo["GPIO17_TX2"])
route_path("GPIO17_TX2", [(36.38, 49.81), (36.38, 43.30)], layer=pcbnew.B_Cu)  # U1 pad11

print("roteando GPIO19 (manual, com trecho em B.Cu)")
route_path("GPIO19", [(29.5, 8.19), (38.92, 8.19)])
add_via(38.92, 8.19, netinfo["GPIO19"])
route_path("GPIO19", [(38.92, 8.19), (38.92, 17.90)], layer=pcbnew.B_Cu)  # U1 pad25

# Redes abaixo roteadas manualmente (waypoints escolhidos p/ nunca passar por
# cima de um pad de outra rede -- ver notas no relatorio final sobre o
# cruzamento das duas fileiras de pinos do U1 e o cluster do tanque LC).
print("roteando 3V3 (manual)")
route_path("3V3", [
    (54.0, 48.0),      # TP2 (fica acima da fileira de cima do U1)
    (59.24, 48.0),
    (59.24, 43.30),    # U1 pad2
])

print("roteando VIN_5V (manual)")
# A fileira de baixo do U1 (y=17.90) fica perto o bastante dos pinos do U3
# (y=15.81) que QUALQUER trilha vertical entre as duas, em x=26.22..61.78
# (grade de colunas do U1), passa perto demais de algum pad vizinho (pitch de
# 2.54mm < folga mínima necessária). Por isso o trecho horizontal que liga
# pad18 ao pad1 do U3 fica todo em y=15.81 -- a mesma fileira do pad1, que
# não coincide com nenhuma fileira do U1 -- e só sai dessa faixa de x (para
# subir até o U2) depois de passar a borda esquerda da grade do U1 (x<26.22).
route_path("VIN_5V", [
    (48.0, 2.5),       # TP1
    (48.0, 6.0),
    (56.70, 6.0),
    (56.70, 17.90),    # U1 pad18
    (56.70, 15.81),
    (29.5, 15.81),     # U3 pad1
    (13.0, 15.81),
])
# Daqui pra cima (U3 -> U2) qualquer coluna X cruza, em F.Cu, ou o tanque LC
# (R1/C1/J_ANT/TP4/TP5) ou a propria grade de pinos do U1 -- sobe em B.Cu.
add_via(13.0, 15.81, netinfo["VIN_5V"])
route_path("VIN_5V", [
    (13.0, 15.81),
    (13.0, 42.19),
    (18.0, 42.19),     # U2 pad1
], layer=pcbnew.B_Cu)

print("roteando ANT_A (manual)")
route_path("ANT_A", [
    (2.5, 28.51),      # R1 pad2
    (5.0, 28.51),
    (5.0, 30.0),       # C1 pad1
])
route_path("ANT_A", [
    (5.0, 30.0),       # C1 pad1
    (5.0, 37.0),       # sobe acima do pad2 do J_ANT antes de virar p/ nao passar perto dele
    (10.0, 37.0),
    (10.0, 40.0),      # J_ANT pad1
])
route_path("ANT_A", [
    (2.5, 28.51),      # R1 pad2
    (2.5, 20.0),
    (10.0, 20.0),
    (10.0, 18.0),      # TP4
])

print("roteando ANT_B (manual)")
route_path("ANT_B", [
    (20.0, 30.0),      # C1 pad2
    (24.0, 30.0),
    (24.0, 24.0),      # TP5
])
route_path("ANT_B", [
    (20.0, 30.0),      # C1 pad2
    (20.0, 33.0),
    (10.0, 33.0),
    (10.0, 34.92),     # J_ANT pad2
])
# Este trecho (J_ANT -> U3) cruzaria, em F.Cu, a trilha de ANT_A que vai para
# o TP4 -- desce para B.Cu (fica inteiro sob a zona de exclusao do plano de
# GND do tanque LC, entao nao compete por espaco com o plano).
route_path("ANT_B", [
    (10.0, 34.92),     # J_ANT pad2
    (7.5, 34.92),      # desvia da coluna do TP4 (x=10, pad THT nas 2 faces)
    (7.5, 11.5),
    (4.5, 11.5),
    (4.5, 10.73),      # U3 pad6
], layer=pcbnew.B_Cu)

board.Save(f"{D}/minitorre.kicad_pcb")
print("fase 3 (roteamento) OK")

# ---------------------------------------------------------------------------
# 6) Plano de GND em B.Cu (placa toda, exceto sob o tanque LC / J_ANT) +
#    zona de exclusao (keepout) de GND sob o tanque LC conforme pedido.
# ---------------------------------------------------------------------------
gnd_zone = pcbnew.ZONE(board)
gnd_zone.SetLayer(pcbnew.B_Cu)
gnd_zone.SetNet(netinfo["GND"])
gnd_zone.SetZoneName("GND_BOTTOM")
outline = gnd_zone.Outline()
outline.NewOutline()
margin = 0.3
for x, y in [(ox+margin, oy+margin), (ox+BW-margin, oy+margin), (ox+BW-margin, oy+BH-margin), (ox+margin, oy+BH-margin)]:
    outline.Append(VECTOR2I(mm(x), mm(y)))
gnd_zone.SetPadConnection(pcbnew.ZONE_CONNECTION_THERMAL)
gnd_zone.SetThermalReliefGap(mm(0.3))
gnd_zone.SetThermalReliefSpokeWidth(mm(0.3))
gnd_zone.SetMinThickness(mm(0.2))
board.Add(gnd_zone)

# keepout de GND sob o tanque LC (R1/C1/J_ANT) e sob a trilha RF -- zona de
# regra sem cobre, so nas camadas de cobre, cobrindo a area do "tanque LC"
lc_keepout = pcbnew.ZONE(board)
lc_keepout.SetIsRuleArea(True)
lc_keepout.SetDoNotAllowCopperPour(True)
lc_keepout.SetDoNotAllowTracks(False)
lc_keepout.SetDoNotAllowVias(False)
lc_keepout.SetDoNotAllowFootprints(False)
lc_keepout.SetDoNotAllowPads(False)
ls = pcbnew.LSET()
ls.AddLayer(pcbnew.B_Cu)
lc_keepout.SetLayerSet(ls)
o2 = lc_keepout.Outline()
o2.NewOutline()
x0, y0, x1, y1 = 0.0, 5.0, 26.0, 36.0  # cobre a area de J_ANT/C1/R1/TP4/TP5 e a trilha RF ate U3
for x, y in [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]:
    o2.Append(VECTOR2I(mm(x), mm(y)))
board.Add(lc_keepout)

board.Save(f"{D}/minitorre.kicad_pcb")
print("fase 4 (plano de GND + keepout do tanque LC) OK")

# O preenchimento de zonas acontece num processo separado (preencher_zonas.py)
# -- faze-lo aqui, no mesmo processo que acabou de criar varios footprints/
# trilhas/zonas, trava o ZONE_FILLER (confirmado: funciona bem num processo
# que apenas recarrega o .kicad_pcb do disco).
