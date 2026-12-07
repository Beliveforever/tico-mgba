"""Build the WoPlay UI schema for disc-based libretro modules."""
import json
import sys
from copy import deepcopy
from pathlib import Path

native, host, output = map(Path, sys.argv[1:])
def read(file):
    return json.loads(file.read_text(encoding="utf8"))

def write(file, data):
    file.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf8")

source = read(native / "module/settings.json")
core = source["core_id"]
psp = core == "ppsspp"
settings = read(host / "module/settings.json")
for key in ("core_id", "display_name", "config_file", "slugs"):
    settings[key] = source[key]
for tab in settings["tabs"]:
    for section in tab["sections"]:
        for option in section["options"]:
            if option["key"]=="analog_dpad": option["default"]="disabled"
            if not psp and option["key"] in ("quick_save_hotkey", "quick_load_hotkey"):
                option["default"] = {"quick_save_hotkey":"StickR+A|Key:F5","quick_load_hotkey":"StickR+B|Key:F8"}[option["key"]]
            if not psp and option["key"] == "menu_hotkey": option["default"] = "Plus+Minus|Key:F1"
            if option["key"]=="rewind_hotkey": option["default"]="None"
        section["options"] = [
            o for o in section["options"]
            if not o["key"].startswith(("mgba_", "vibration", "rewind_"))
        ]
    tab["sections"] = [s for s in tab["sections"] if s["options"]]

def enum(key, label, values, default, restart=False):
    return {"key":key, "type":"enum", "label":label, "default":default, "restart":restart,
            "choices":[{"value":value,"label":name} for value,name in values]}

native_options = []
if psp:
    keys = {"ppsspp_cpu_core","ppsspp_psp_model","ppsspp_memstick_inserted","ppsspp_language",
            "ppsspp_locked_cpu_speed","ppsspp_io_timing_method","ppsspp_frameskip","ppsspp_auto_frameskip",
            "ppsspp_button_preference","ppsspp_analog_deadzone","ppsspp_analog_sensitivity","ppsspp_analog_is_circular"}
    for tab in source["tabs"]:
        for section in tab["sections"]:
            for option in section["options"]:
                if option["key"] in keys:
                    if option["key"] in ("ppsspp_psp_model", "ppsspp_cpu_core", "ppsspp_language"):
                        option["restart"] = True
                    native_options.append(option)
    windows = [(str(i),f"0x{0x08800000+i*0x100000:08X} – 0x{0x088fffff+i*0x100000:08X}") for i in range(56)]
    native_options.append(enum("ppsspp_search_page","PSP RAM · 1 MiB",windows,"0"))
else:
    bios_names = ("saturn_bios.bin","sega_101.bin","mpr-17933.bin","sega_100.bin","sega1003.bin","sega_100a.bin")
    native_options.append(enum("yabasanshiro_bios","BIOS",[("auto","Auto"),("hle","HLE")]+[(name,name) for name in bios_names],"auto",True))
    native_options.append(enum("yabasanshiro_addon_cart","RAM cartridge",
                          [("none","—"),("1M_extended_ram","1 MiB"),("4M_extended_ram","4 MiB")],"4M_extended_ram",True))
    native_options.append(enum("yabasanshiro_frameskip","Auto frameskip",
                          [("enabled","On"),("disabled","Off")],"enabled"))
settings["tabs"][0]["sections"].insert(0,{"title":source["display_name"],"options":native_options})
controls = settings["tabs"][2]["sections"]
mapping = controls[0]
options = mapping["options"]
for key,label,fallback in ([("map_x","△","X"),("map_y","□","Y")] if psp else
                            [("map_x","Y","X"),("map_y","X","Y"),("map_lt","L","ZL"),("map_rt","R","ZR")]):
    options.append({"key":key,"type":"binding","label":label,"default":fallback})
labels = {"map_a":"○","map_b":"×"} if psp else {"map_a":"B","map_b":"A","map_l":"C","map_r":"Z"}
for option in options:
    if option["key"] in labels: option["label"] = labels[option["key"]]
if psp:
    for direction, symbol, key in [("up","↑","W"),("down","↓","S"),("left","←","A"),("right","→","D")]:
        options.append({"key":"map_analog_"+direction,"type":"binding","label":"Analog "+symbol,"default":"Key:"+key})
if not psp:
    mapping["title"] = "P1"
    mapping["options"] = [o for o in options if o["key"] != "map_select"]
    for port in range(1,3):
        native_options.append(enum(f"yabasanshiro_multitap_port{port}",f"Multitap · Port {port}",
                                   [("disabled","Off"),("enabled","6 pads")],"disabled",True))
    for player in range(1,13):
        section = mapping if player == 1 else deepcopy(mapping)
        if player > 1:
            section["title"] = f"P{player}"
            section["options"] = [o for o in section["options"] if o["type"]=="binding"]
            for option in section["options"]:
                option["key"] = f"p{player}_" + option["key"]
            controls.insert(player-1,section)
        section["options"].insert(0,enum(f"yabasanshiro_pad{player}","Controller",
                                        [("digital","Saturn Pad"),("analog","3D Control Pad")],"digital",True))
settings["choice_sets"] = {**source.get("choice_sets",{}),**settings.get("choice_sets",{})}
(output / "lang").mkdir(parents=True, exist_ok=True)
write(output / "settings.json", settings)
for lang in (host / "lang").glob("*.json"):
    local = native / "lang" / lang.name
    write(output / "lang" / lang.name, {**read(lang), **(read(local) if local.exists() else {})})
