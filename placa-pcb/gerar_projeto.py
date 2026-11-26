#!/usr/bin/env python3
"""Gera minitorre.kicad_pro, sym-lib-table e fp-lib-table."""
import json, os

D = os.path.dirname(__file__)

pro = {
    "board": {
        "design_settings": {
            "defaults": {
                "board_outline_line_width": 0.1,
                "copper_line_width": 0.2,
                "copper_text_size_h": 1.5,
                "copper_text_size_v": 1.5,
                "silk_line_width": 0.12,
                "silk_text_size_h": 1.0,
                "silk_text_size_v": 1.0
            },
            "rules": {
                "allow_blind_buried_vias": False,
                "allow_microvias": False,
                "max_error": 0.005,
                "min_clearance": 0.2,
                "min_connection": 0.0,
                "min_copper_edge_clearance": 0.3,
                "min_hole_clearance": 0.25,
                "min_hole_to_hole": 0.25,
                "min_microvia_diameter": 0.2,
                "min_microvia_drill": 0.1,
                "min_resolved_spokes": 2,
                "min_silk_clearance": 0.15,
                "min_text_height": 0.6,
                "min_text_thickness": 0.12,
                "min_through_hole_diameter": 0.3,
                "min_track_width": 0.25,
                "min_via_annular_width": 0.13,
                "min_via_diameter": 0.6,
                "solder_mask_to_copper_clearance": 0.05,
                "use_height_for_length_calcs": True
            }
        },
        "layer_presets": [],
        "viewports": []
    },
    "boards": [],
    "cvpcb": {"equivalence_files": []},
    "erc": {
        "erc_exclusions": [],
        "meta": {"version": 0},
        "pin_map": [],
        "rule_severities": {}
    },
    "libraries": {
        "pinned_footprint_libs": [],
        "pinned_symbol_libs": []
    },
    "meta": {"filename": "minitorre.kicad_pro", "version": 1},
    "net_settings": {
        "classes": [
            {
                "bus_width": 12, "clearance": 0.2, "diff_pair_gap": 0.25,
                "diff_pair_via_gap": 0.25, "diff_pair_width": 0.2, "line_style": 0,
                "microvia_diameter": 0.508, "microvia_drill": 0.127, "name": "Default",
                "pcb_color": "rgba(0, 0, 0, 0.000)", "priority": 2147483647,
                "schematic_color": "rgba(0, 0, 0, 0.000)", "track_width": 0.25,
                "via_diameter": 0.6, "via_drill": 0.3, "wire_width": 6
            },
            {
                "bus_width": 12, "clearance": 0.2, "diff_pair_gap": 0.25,
                "diff_pair_via_gap": 0.25, "diff_pair_width": 0.2, "line_style": 0,
                "microvia_diameter": 0.508, "microvia_drill": 0.127, "name": "Power",
                "pcb_color": "rgba(200, 52, 52, 1.000)", "priority": 1,
                "schematic_color": "rgba(200, 52, 52, 1.000)", "track_width": 0.6,
                "via_diameter": 0.8, "via_drill": 0.4, "wire_width": 6
            },
            {
                "bus_width": 12, "clearance": 0.25, "diff_pair_gap": 0.25,
                "diff_pair_via_gap": 0.25, "diff_pair_width": 0.2, "line_style": 0,
                "microvia_diameter": 0.508, "microvia_drill": 0.127, "name": "RF_Antena",
                "pcb_color": "rgba(237, 142, 42, 1.000)", "priority": 0,
                "schematic_color": "rgba(237, 142, 42, 1.000)", "track_width": 0.8,
                "via_diameter": 0.9, "via_drill": 0.5, "wire_width": 6
            }
        ],
        "meta": {"version": 4},
        "net_colors": None,
        "netclass_assignments": None,
        "netclass_patterns": [
            {"netclass": "Power", "pattern": "VIN_5V"},
            {"netclass": "Power", "pattern": "GND"},
            {"netclass": "RF_Antena", "pattern": "ANT_A"},
            {"netclass": "RF_Antena", "pattern": "ANT_B"},
            {"netclass": "RF_Antena", "pattern": "MOTOR_A1"}
        ]
    },
    "pcbnew": {"last_paths": {"gencad": "", "idf": "", "netlist": "", "specctra_dsn": "", "step": "", "vrml": ""},
               "page_layout_descr_file": ""},
    "schematic": {
        "annotate_start_num": 0,
        "drawing": {
            "dashed_lines_dash_length_ratio": 12.0,
            "dashed_lines_gap_length_ratio": 3.0,
            "default_line_thickness": 6.0,
            "default_text_size": 50.0,
            "field_names": [],
            "intersheets_ref_own_page": False,
            "intersheets_ref_prefix": "",
            "intersheets_ref_short": False,
            "intersheets_ref_show": False,
            "intersheets_ref_suffix": "",
            "junction_size_choice": 3,
            "label_size_ratio": 0.375,
            "pin_symbol_size": 25.0,
            "text_offset_ratio": 0.15
        },
        "legacy_lib_dir": "", "legacy_lib_list": [], "meta": {"version": 1},
        "net_format_name": "", "page_layout_descr_file": "", "plot_directory": "",
        "spice_adjust_passive_values": False, "spice_current_sheet_as_root": False,
        "spice_external_command": "spice \"%I\"", "spice_model_current_sheet_as_root": True,
        "spice_save_all_currents": False, "spice_save_all_dissipations": False,
        "spice_save_all_voltages": False, "subpart_first_id": 65, "subpart_id_separator": 0
    },
    "sheets": [["5f234e6e-0000-0000-0000-000000000000", ""]],
    "text_variables": {}
}

with open(f"{D}/minitorre.kicad_pro", "w") as f:
    json.dump(pro, f, indent=2)

sym_lib_table = '''(sym_lib_table
\t(version 7)
\t(lib (name "minitorre")(type "KiCad")(uri "${KIPRJMOD}/minitorre.kicad_sym")(options "")(descr "Simbolos do projeto Minitorre"))
\t(lib (name "Device")(type "KiCad")(uri "${KICAD9_SYMBOL_DIR}/Device.kicad_sym")(options "")(descr ""))
\t(lib (name "Connector")(type "KiCad")(uri "${KICAD9_SYMBOL_DIR}/Connector.kicad_sym")(options "")(descr ""))
\t(lib (name "Connector_Generic")(type "KiCad")(uri "${KICAD9_SYMBOL_DIR}/Connector_Generic.kicad_sym")(options "")(descr ""))
)
'''
with open(f"{D}/sym-lib-table", "w") as f:
    f.write(sym_lib_table)

fp_lib_table = '''(fp_lib_table
\t(version 7)
\t(lib (name "minitorre")(type "KiCad")(uri "${KIPRJMOD}/minitorre.pretty")(options "")(descr "Footprints do projeto Minitorre"))
\t(lib (name "Resistor_THT")(type "KiCad")(uri "${KICAD9_FOOTPRINT_DIR}/Resistor_THT.pretty")(options "")(descr ""))
\t(lib (name "TerminalBlock_Phoenix")(type "KiCad")(uri "${KICAD9_FOOTPRINT_DIR}/TerminalBlock_Phoenix.pretty")(options "")(descr ""))
\t(lib (name "TestPoint")(type "KiCad")(uri "${KICAD9_FOOTPRINT_DIR}/TestPoint.pretty")(options "")(descr ""))
\t(lib (name "MountingHole")(type "KiCad")(uri "${KICAD9_FOOTPRINT_DIR}/MountingHole.pretty")(options "")(descr ""))
)
'''
with open(f"{D}/fp-lib-table", "w") as f:
    f.write(fp_lib_table)

print("ok: minitorre.kicad_pro, sym-lib-table, fp-lib-table")
