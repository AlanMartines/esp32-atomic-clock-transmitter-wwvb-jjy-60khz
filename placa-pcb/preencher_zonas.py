#!/usr/bin/env python3
"""Recarrega minitorre.kicad_pcb do disco (evita o crash do ZONE_FILLER
quando chamado no mesmo processo que acabou de criar/mexer em muitos
footprints/trilhas/zonas) e preenche todas as zonas de cobre."""
import os
import pcbnew

D = os.path.dirname(__file__)
board = pcbnew.LoadBoard(f"{D}/minitorre.kicad_pcb")
filler = pcbnew.ZONE_FILLER(board)
ok = filler.Fill(board.Zones())
print("fill ok:", ok)
board.Save(f"{D}/minitorre.kicad_pcb")
print("zonas preenchidas e board salvo")
