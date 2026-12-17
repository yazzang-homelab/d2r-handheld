#!/usr/bin/env python3
"""mkbrickmod.py: Reproducibly generates the Trimui Brick 3.2" 1024x768 (4:3)
Pure-Offline UI & Lightweight 2D Menu Overhaul native D2R mod.

Reads original UI JSON layouts from game/update/romfs via tools/casc.py,
applies structured 4:3 pocket & offline 2D menu transformations, validates
every emitted JSON (strict JSON syntax + zero dangling navigation targets),
and writes brick-mod/mods/brick/brick.mpq/.
"""
import argparse
import json
import os
import shutil
import struct
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(SCRIPT_DIR)
sys.path.insert(0, SCRIPT_DIR)

import casc  # noqa: E402


# ---------------------------------------------------------------------------
# Relaxed D2R JSON5 -> Python object parser
# ---------------------------------------------------------------------------

def strip_json_comments_and_trailing_commas(text: str) -> str:
    """Strip // and /* */ comments and trailing commas outside string literals."""
    out = []
    i = 0
    n = len(text)
    in_str = False
    while i < n:
        ch = text[i]
        if in_str:
            out.append(ch)
            if ch == '\\' and i + 1 < n:
                i += 1
                out.append(text[i])
            elif ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            out.append(ch)
            i += 1
            continue
        if ch == '/' and i + 1 < n:
            nxt = text[i + 1]
            if nxt == '/':
                i += 2
                while i < n and text[i] != '\n':
                    i += 1
                continue
            if nxt == '*':
                i += 2
                while i + 1 < n and not (text[i] == '*' and text[i + 1] == '/'):
                    i += 1
                i += 2
                continue
        out.append(ch)
        i += 1

    # Second pass: remove trailing commas before '}' or ']' outside strings
    s = ''.join(out)
    res = []
    i = 0
    n = len(s)
    in_str = False
    while i < n:
        ch = s[i]
        if in_str:
            res.append(ch)
            if ch == '\\' and i + 1 < n:
                i += 1
                res.append(s[i])
            elif ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            res.append(ch)
            i += 1
            continue
        if ch == ',':
            j = i + 1
            while j < n and s[j] in ' \t\r\n':
                j += 1
            if j < n and s[j] in '}]':
                i += 1
                continue
        res.append(ch)
        i += 1
    return ''.join(res)


def loads_d2r_json(raw: bytes, label: str) -> dict:
    text = raw.decode('utf-8-sig')
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        pass
    cleaned = strip_json_comments_and_trailing_commas(text)
    try:
        return json.loads(cleaned)
    except json.JSONDecodeError as exc:
        raise SystemExit(f'{label}: failed to parse D2R JSON: {exc}') from exc


# ---------------------------------------------------------------------------
# Widget tree helpers
# ---------------------------------------------------------------------------

def widget_name(node: dict) -> str:
    return node.get('name') or node.get('Name') or ''


def find_child(node: dict, name: str):
    for child in node.get('children', []):
        if widget_name(child) == name:
            return child
    return None


def remove_children(node: dict, names: set) -> None:
    if 'children' in node:
        node['children'] = [c for c in node['children'] if widget_name(c) not in names]


def remove_children_by_type(node: dict, types: set) -> None:
    if 'children' in node:
        node['children'] = [c for c in node['children'] if c.get('type') not in types]


def ensure_fields(node: dict) -> dict:
    return node.setdefault('fields', {})


def make_backdrop(name: str = 'BrickBackdrop') -> dict:
    return {
        'type': 'RectangleWidget',
        'name': name,
        'fields': {
            'fitToScreen': True,
            'color': [0.04, 0.03, 0.035, 1.0],
        },
    }


def collect_widget_names(node: dict, out: set) -> None:
    nm = widget_name(node)
    if nm:
        out.add(nm)
    for child in node.get('children', []):
        if isinstance(child, dict):
            collect_widget_names(child, out)


def validate_navigation(doc: dict, rel_path: str) -> list:
    """Verify no navigation target or defaultWidget points to a missing widget."""
    names = set()
    collect_widget_names(doc, names)
    errors = []

    def walk(node: dict):
        fields = node.get('fields')
        if isinstance(fields, dict):
            nav = fields.get('navigation')
            if isinstance(nav, dict):
                for direction, target in nav.items():
                    if isinstance(target, dict) and 'name' in target:
                        tname = target['name']
                        if tname and tname not in names:
                            errors.append(
                                f'{rel_path}: widget {widget_name(node)!r} '
                                f'navigation.{direction} -> missing {tname!r}'
                            )
            dw = fields.get('defaultWidget')
            if isinstance(dw, str) and dw and dw not in names:
                errors.append(
                    f'{rel_path}: defaultWidget -> missing {dw!r}'
                )
            elif isinstance(dw, list):
                for item in dw:
                    if isinstance(item, str) and item and item not in names:
                        errors.append(
                            f'{rel_path}: defaultWidget item -> missing {item!r}'
                        )
        for child in node.get('children', []):
            if isinstance(child, dict):
                walk(child)

    walk(doc)
    return errors


# ---------------------------------------------------------------------------
# 1. Pocket 3.2" 4:3 Profiles
# ---------------------------------------------------------------------------

# 4:3 logical resolution is 2880x2160 (x in [-1440..+1440]).
# Keep all panel rects strictly inside [-1400..+1400] with ConsoleUIScale=1.04.
POCKET_RECTS_43 = {
    'ConsoleUIScale': 1.04,
    'ConsoleLeftPanelRect': {'x': -1366, 'y': -582, 'width': 1305, 'height': 1421, 'scale': 1.0},
    'ConsoleRightPanelRect': {'x': -8, 'y': -608, 'width': 1408, 'height': 1486, 'scale': 1.0},
    'ConsoleCenterPanelRect': {'x': -932, 'y': -590, 'width': 1793, 'height': 1416, 'scale': '$ConsoleUIScale'},
    'ControllerOverlayRect': {'x': -1400, 'y': 90, 'width': 2880, 'height': 1763, 'scale': 0.972},
    'QuestLogPanelOriginalRect': {'x': -933, 'y': -590, 'width': 1795, 'height': 1415, 'scale': '$ConsoleUIScale'},
    'CharacterStatsPanelRect': {'x': -1370, 'y': -580, 'width': 2740, 'height': 1416, 'scale': 1.0},
    'PauseLayoutRect': {'x': -932, 'y': 256, 'scale': '$ConsoleUIScale'},
    'QuestLogSpeechPanelRect': {'x': -120, 'y': 1050, 'width': 1442, 'height': 378, 'scale': '$ConsoleUIScale'},
    'SettingsPanelRect': {'y': -20, 'scale': '$ConsoleUIScale'},
    'OptionsPanelRect': {'x': -900, 'y': 390, 'width': 1730, 'height': 1284, 'scale': '$ConsoleUIScale'},
    'MessageLogPanelRect': {'x': -921, 'y': 256, 'width': 1771, 'height': 1400, 'scale': '$ConsoleUIScale'},
    'UISwitcherRect': {'x': -1400, 'y': 90, 'width': 2800, 'height': 1600, 'scale': 0.972},
    'AdvancedStatsPanelRect': {'x': -1386, 'y': -237, 'scale': 1.0},
    'SettingsPanelAnchorRect': {'x': -1014, 'y': -1006, 'width': 1950, 'height': 1763, 'scale': '$ConsoleUIScale'},
    'SettingsPanelBackgroundRect': {
        'x': -934, 'y': 248, 'width': '$OptionsPanelWidth', 'height': '$OptionsPanelHeight', 'scale': '$ConsoleUIScale',
    },
    'SettingsPanelTabsRect': {
        'x': -896, 'y': 262, 'width': '$OptionsPanelWidth', 'height': 121, 'scale': '$ConsoleUIScale',
    },
    'LootFilterOptionsPanelRect': {
        'x': -900, 'y': 262, 'width': '$LootFilterOptionsPanelWidth',
        'height': '$LootFilterOptionsPanelHeight', 'scale': '$ConsoleUIScale',
    },
    'LootFilterItemTabRect': {'x': -920, 'y': 670, 'width': 1770, 'height': 1000, 'scale': '$ConsoleUIScale'},
    'ChronicleRewardsControllerRect': {'x': -932, 'y': 256, 'width': 0, 'height': 0, 'scale': '$ConsoleUIScale'},
}

POCKET_FONTS_HD = {
    'SmallFontSize': 36,
    'MediumFontSize': 40,
    'XMediumFontSize': 42,
    'MediumLargeFontSize': 46,
    'XMediumLargeFontSize': 48,
    'LargeFontSize': 52,
    'TooltipFontSize': 48,
    'SmallPanelFontSize': 38,
}

POCKET_FONTS_LV = {
    'SmallFontSize': 42,
    'MediumFontSize': 44,
    'XMediumFontSize': 44,
    'MediumLargeFontSize': 46,
    'XMediumLargeFontSize': 48,
    'LargeFontSize': 52,
    'TooltipFontSize': 48,
    'SmallPanelFontSize': 38,
}


def transform_profile_console_hd(doc: dict) -> dict:
    doc.update(POCKET_FONTS_HD)
    doc.update(POCKET_RECTS_43)
    return doc


def transform_profile_console_lv(doc: dict) -> dict:
    doc.update(POCKET_FONTS_LV)
    doc.update(POCKET_RECTS_43)
    return doc


def transform_profile_handheld_hd(doc: dict) -> dict:
    doc.update(POCKET_FONTS_HD)
    doc['LootFilterOptionsPanelRect'] = POCKET_RECTS_43['LootFilterOptionsPanelRect']
    doc['LootFilterItemTabRect'] = POCKET_RECTS_43['LootFilterItemTabRect']
    return doc


def transform_profile_handheld_lv(doc: dict) -> dict:
    doc.update(POCKET_FONTS_LV)
    return doc


# ---------------------------------------------------------------------------
# 2. Title Screen (4:3 centered, no debug/BGS/Blizz clutter)
# ---------------------------------------------------------------------------

TITLE_HIDDEN_WIDGETS = {
    'BGSAddressTextBox',
    'EnvironmentSettingsTextBox',
    'BuildVersionTextBox',
    'BlizzLogo',
}


def transform_title_screen(doc: dict) -> dict:
    for child in doc.get('children', []):
        nm = widget_name(child)
        if nm in TITLE_HIDDEN_WIDGETS:
            f = ensure_fields(child)
            f['visible'] = False
            f['rect'] = {'x': 0, 'y': 0, 'width': 0, 'height': 0}
        elif nm in ('InputPrompt', 'LoadingPrompt'):
            f = ensure_fields(child)
            f['anchor'] = {'x': 0.5, 'y': 0.85}
            f['rect'] = {'x': 0, 'y': 0}
        elif nm == 'Copyright':
            f = ensure_fields(child)
            f['anchor'] = {'x': 0.5, 'y': 0.96}
            f['rect'] = {'x': 0, 'y': 0}
        elif nm == 'LoadingScreen':
            # Center the loading logo cleanly for 4:3
            offsets = {
                'FullGlow': {'x': -200, 'y': -210, 'scale': 0.5},
                'Logo': {'x': -199, 'y': -202, 'scale': 0.5},
                'ResurrectedText': {'x': -170, 'y': -36, 'scale': 0.5},
                'BottomFlames': {'x': -119, 'y': -18, 'scale': 0.5},
            }
            for sub in child.get('children', []):
                snm = widget_name(sub)
                if snm in offsets:
                    sf = ensure_fields(sub)
                    sf['anchor'] = {'x': 0.5, 'y': 0.5}
                    sf['rect'] = offsets[snm]
    return doc


# ---------------------------------------------------------------------------
# 3. Main Menu (Kill 3D Diorama, Pure Offline, 4:3 Reflow)
# ---------------------------------------------------------------------------

MAIN_MENU_3D_WIDGETS = {
    'Act1Camera', 'Act2Camera', 'Act3Camera', 'Act4Camera', 'Act5Camera',
    'PreloadAmazon', 'PreloadSorceress', 'PreloadNecromancer', 'PreloadPaladin',
    'PreloadBarbarian', 'PreloadDruid', 'PreloadAssassin', 'PreloadWarlock',
    'Player',
    'Act1Player', 'Act2Player', 'Act3Player', 'Act4Player', 'Act5Player',
}
MAIN_MENU_3D_TYPES = {'Camera3DWidget', 'PlayerLoaderWidget', 'PlayerMoverWidget'}
MAIN_MENU_ONLINE_WARNINGS = {'OnlineRequirement', 'LadderRequirement', 'LadderIcon'}


def transform_main_menu_base(doc: dict) -> dict:
    remove_children(doc, MAIN_MENU_3D_WIDGETS)
    remove_children_by_type(doc, MAIN_MENU_3D_TYPES)
    children = doc.setdefault('children', [])
    if not any(widget_name(c) == 'BrickBackdrop' for c in children):
        children.insert(0, make_backdrop('BrickBackdrop'))
    return doc


def transform_main_menu_controller(doc: dict) -> dict:
    transform_main_menu_base(doc)
    pic = find_child(doc, 'PlayerInfoContainer')
    if pic is not None:
        remove_children(pic, MAIN_MENU_ONLINE_WARNINGS)
    return doc


def transform_main_menu_console(doc: dict) -> dict:
    transform_main_menu_base(doc)
    pic = find_child(doc, 'PlayerInfoContainer')
    if pic is not None:
        remove_children(pic, MAIN_MENU_ONLINE_WARNINGS)
        pf = ensure_fields(pic)
        pf['anchor'] = {'x': 0.5}
        # 500 + 841 = 1341 <= 1400 (fits cleanly in 4:3 right of ribbon)
        pf['rect'] = {'x': 500, 'y': 855, 'width': 841, 'height': 200}
    legend_bg = find_child(doc, 'LegendBackground')
    if legend_bg is not None:
        lf = ensure_fields(legend_bg)
        lf['anchor'] = {'x': 0.5}
        lf['rect'] = {'x': -889, 'y': 1922, 'width': 1777, 'height': 130}
    return doc


# ---------------------------------------------------------------------------
# 4. Main Menu Button Ribbon (Pure Offline, Clean D-Pad Navigation)
# ---------------------------------------------------------------------------

def transform_main_menu_ribbon_console(doc: dict) -> dict:
    ensure_fields(doc)['defaultWidget'] = 'QuickPlayButton'
    remove_children(doc, {'MotDSection'})
    ribbon = find_child(doc, 'Ribbon')
    if ribbon is not None:
        remove_children(ribbon, {'OnlineMode', 'OfflineMode', 'ModeSelector'})
        btn_layout = {
            'QuickPlayButton': {
                'rect': {'x': 164, 'y': 775},
                'navigation': {
                    'up': {'panelBoundary': True},
                    'down': {'name': 'Settings'},
                    'right': {'panelBoundary': True},
                },
            },
            'Settings': {
                'rect': {'x': 164, 'y': 935},
                'navigation': {
                    'up': {'name': 'QuickPlayButton'},
                    'down': {'name': 'Cinematics'},
                    'right': {'panelBoundary': True},
                },
            },
            'Cinematics': {
                'rect': {'x': 164, 'y': 1095},
                'navigation': {
                    'up': {'name': 'Settings'},
                    'down': {'name': 'Credits'},
                    'right': {'panelBoundary': True},
                },
            },
            'Credits': {
                'rect': {'x': 164, 'y': 1255},
                'navigation': {
                    'up': {'name': 'Cinematics'},
                    'down': {'panelBoundary': True},
                    'right': {'panelBoundary': True},
                },
            },
        }
        for name, updates in btn_layout.items():
            btn = find_child(ribbon, name)
            if btn is not None:
                f = ensure_fields(btn)
                f['rect'] = updates['rect']
                f['navigation'] = updates['navigation']
    return doc


# ---------------------------------------------------------------------------
# 5. Main Menu Links (Strip Online Promo / Community / Store Tiles)
# ---------------------------------------------------------------------------

def transform_main_menu_links_console(doc: dict) -> dict:
    fields = ensure_fields(doc)
    fields.pop('defaultWidget', None)
    stack = find_child(doc, 'LinksStack')
    if stack is not None:
        ensure_fields(stack)['visible'] = False
        stack['children'] = []
    return doc


# ---------------------------------------------------------------------------
# 6. Character Select Panel (Pure Offline Characters Only)
# ---------------------------------------------------------------------------

def transform_character_select_console(doc: dict) -> dict:
    bg = find_child(doc, 'Background')
    if bg is not None:
        cover = find_child(bg, 'BackgroundCover')
        if cover is not None:
            remove_children(cover, {'Online', 'LeftPrompt', 'RightPrompt', 'Tabs'})
            local_btn = find_child(cover, 'Local')
            if local_btn is not None:
                ensure_fields(local_btn)['rect'] = {'x': 240, 'y': 55}
    return doc


# ---------------------------------------------------------------------------
# 7. Online Play Mode Modal (Offline Only)
# ---------------------------------------------------------------------------

def transform_online_play_mode_modal(doc: dict) -> dict:
    ensure_fields(doc)['defaultWidget'] = 'Offline'
    frame = find_child(doc, 'Frame')
    if frame is not None:
        remove_children(frame, {'Online'})
        offline = find_child(frame, 'Offline')
        if offline is not None:
            of = ensure_fields(offline)
            of['rect'] = {'x': 36, 'y': 110, 'width': 408}
            of.pop('navigation', None)
    return doc


# ---------------------------------------------------------------------------
# 8. Play Panel (Solo Play Centered in 4:3, No Multiplayer Lobby)
# ---------------------------------------------------------------------------

def transform_play_panel_console(doc: dict) -> dict:
    f = ensure_fields(doc)
    f['defaultWidget'] = 'SoloPlayButton'
    f['anchor'] = {'x': 0.5}
    # Solo column is ~920px wide; x=-478 centers it cleanly inside 2880 at scale=1.04
    f['rect'] = {'x': -478, 'y': 258, 'scale': '$ConsoleUIScale'}

    remove_children(doc, {
        'CreateGameTitle', 'CreateGameButton', 'CreateGameDetails',
        'JoinGameTitle', 'JoinGameButton', 'JoinGameDetails',
    })

    bg = find_child(doc, 'Background')
    if bg is not None:
        # Replace wide 3-column lobby image with a clean single-column gothic panel frame
        bg['type'] = 'RectangleWidget'
        bg['fields'] = {
            'rect': {'x': -20, 'y': 0, 'width': 960, 'height': 1420},
            'color': [0.06, 0.05, 0.055, 0.92],
        }

    solo = find_child(doc, 'SoloPlayButton')
    if solo is not None:
        ensure_fields(solo).pop('navigation', None)

    legend = find_child(doc, 'Legend')
    if legend is not None:
        ensure_fields(legend)['rect'] = {'x': -400, 'y': 1490, 'width': 1720, 'height': 100}
    return doc


# ---------------------------------------------------------------------------
# 9. Character Create Panel (Kill 3D Campfire Camera, 2D Backdrop, 4:3 Grid)
# ---------------------------------------------------------------------------

CLASS_ORDER = [
    'Amazon', 'Assassin', 'Necromancer', 'Barbarian',
    'Paladin', 'Sorceress', 'Warlock', 'Druid',
]

# 8 classes across [-1320..+1310] (width 320, stride 330 => fits cleanly in [-1320..+1320])
CLASS_RECTS_43 = {
    name: {'x': -1320 + idx * 330, 'y': 600, 'width': 320, 'height': 960}
    for idx, name in enumerate(CLASS_ORDER)
}


def strip_camera_and_add_backdrop(doc: dict) -> None:
    remove_children(doc, {'Camera'})
    remove_children_by_type(doc, {'Camera3DWidget'})
    children = doc.setdefault('children', [])
    if not any(widget_name(c) == 'BrickBackdrop' for c in children):
        children.insert(0, make_backdrop('BrickBackdrop'))


def transform_char_create_base(doc: dict) -> dict:
    strip_camera_and_add_backdrop(doc)
    for cname, rect in CLASS_RECTS_43.items():
        w = find_child(doc, cname)
        if w is not None:
            ensure_fields(w)['rect'] = rect
    info = find_child(doc, 'InfoContainer')
    if info is not None:
        ct = find_child(info, 'ClassTitle')
        if ct is not None:
            ensure_fields(ct)['rect'] = {'x': -600, 'y': 270, 'width': 1200, 'height': 70}
        cd = find_child(info, 'ClassDescription')
        if cd is not None:
            ensure_fields(cd)['rect'] = {'x': -700, 'y': 365, 'width': 1400, 'height': 180}
    return doc


def transform_char_create_controller(doc: dict) -> dict:
    strip_camera_and_add_backdrop(doc)
    return doc


def transform_char_create_console(doc: dict) -> dict:
    strip_camera_and_add_backdrop(doc)
    for idx, cname in enumerate(CLASS_ORDER):
        w = find_child(doc, cname)
        if w is not None:
            f = ensure_fields(w)
            f['rect'] = CLASS_RECTS_43[cname]
            nav = {}
            if idx > 0:
                nav['left'] = {'name': CLASS_ORDER[idx - 1]}
            if idx + 1 < len(CLASS_ORDER):
                nav['right'] = {'name': CLASS_ORDER[idx + 1]}
            f['navigation'] = nav
    info = find_child(doc, 'InfoContainer')
    if info is not None:
        ct = find_child(info, 'ClassTitle')
        if ct is not None:
            ensure_fields(ct)['rect'] = {'x': -600, 'y': 270, 'width': 1200, 'height': 70}
        cd = find_child(info, 'ClassDescription')
        if cd is not None:
            ensure_fields(cd)['rect'] = {'x': -700, 'y': 365, 'width': 1400, 'height': 180}
    legend = find_child(doc, 'CharacterCreateLegend')
    if legend is not None:
        ensure_fields(legend)['rect'] = {'x': -600, 'y': 1840, 'width': 1200, 'height': 160}
    return doc


# ---------------------------------------------------------------------------
# 10. In-Game 4:3 HUD, Settings (4 Offline Tabs), Pause Menu
# ---------------------------------------------------------------------------

def transform_hud_panel_controller(doc: dict) -> dict:
    f = ensure_fields(doc)
    # Original rect {-1473, -417} spans 2946px; at scale=0.94 centered x=-1384,
    # HealthBall [-1251..-924] and ManaBall [+922..+1249] fit cleanly inside 4:3 [-1440..+1440].
    f['rect'] = {'x': -1384, 'y': -396, 'scale': 0.94}
    return doc


def transform_settings_panel_console(doc: dict) -> dict:
    tabs = find_child(doc, 'OptionsTabs')
    if tabs is not None:
        tf = ensure_fields(tabs)
        tf['tabCount'] = 4
        tf['inactiveFrames'] = [1, 1, 1, 1]
        tf['activeFrames'] = [0, 0, 0, 0]
        tf['textStrings'] = ['@OptionsMenuVideo', '@Audio', '@Gameplay', '@Controls']
        tf['tabMessages'] = [
            'SettingsPanelMessage:CheckChanges:VideoOptionsPanel',
            'SettingsPanelMessage:CheckChanges:SoundOptionsPanel',
            'SettingsPanelMessage:CheckChanges:GameplayOptionsPanel',
            'SettingsPanelMessage:CheckChanges:KeyBindingMenu',
        ]
    return doc


def transform_pause_layout_controller(doc: dict) -> dict:
    f = ensure_fields(doc)
    f['anchor'] = {'x': 0.5}
    f['rect'] = '$PauseLayoutRect'
    f['defaultWidget'] = 'MessageLog'
    order = ['MessageLog', 'Settings', 'Help', 'Exit']
    for idx, name in enumerate(order):
        btn = find_child(doc, name)
        if btn is not None:
            bf = ensure_fields(btn)
            nav = {}
            if idx > 0:
                nav['up'] = {'name': order[idx - 1]}
            if idx + 1 < len(order):
                nav['down'] = {'name': order[idx + 1]}
            bf['navigation'] = nav
    return doc


def transform_kr_compliance_splash(doc: dict) -> dict:
    """Eliminate the 3-second Korean rating compliance splash & 4K image on boot."""
    remove_children(doc, {'ComplianceSplashScreen'})
    timer = find_child(doc, 'SplashScreenTimer')
    if timer is not None:
        ensure_fields(timer)['time'] = 0.01
    return doc


KO_EN_FONTS = {
    'Exocet',
    'Formal',
    'KoDia',
    'Iris',
    'BlizzardGlobalTraditionalChinese',
}


def transform_global_data_ko_fonts(doc: dict) -> dict:
    """Keep only Korean + English fonts in globaldata.json (drops ~25 MB JP/SC/RU TTF loads)."""
    remapper = find_child(doc, 'LanguageFontRemapper')
    if remapper is not None:
        fields = ensure_fields(remapper)
        info = fields.get('fontLoadingInfo')
        if isinstance(info, list):
            fields['fontLoadingInfo'] = [
                entry for entry in info
                if not isinstance(entry, dict) or entry.get('loadFont') in KO_EN_FONTS
            ]
    return doc


# ---------------------------------------------------------------------------
# Target manifest & main generator
# ---------------------------------------------------------------------------

TRANSFORMS = [
    ('data/global/ui/Layouts/Controller/_profileConsoleHD.json', transform_profile_console_hd),
    ('data/global/ui/Layouts/Controller/_profileConsoleLV.json', transform_profile_console_lv),
    ('data/global/ui/Layouts/Controller/_profileHandheldHD.json', transform_profile_handheld_hd),
    ('data/global/ui/Layouts/Controller/_profileHandheldLV.json', transform_profile_handheld_lv),
    ('data/global/ui/Layouts/KoreaComplianceSplashPanelHD.json', transform_kr_compliance_splash),
    ('data/global/ui/Layouts/TitleScreenPanelHD.json', transform_title_screen),
    ('data/global/ui/Layouts/Controller/TitleScreenPanelHD.json', transform_title_screen),
    ('data/global/ui/Layouts/MainMenuPanelHD.json', transform_main_menu_base),
    ('data/global/ui/Layouts/Controller/MainMenuPanelHD.json', transform_main_menu_controller),
    ('data/global/ui/Layouts/Controller/Console/MainMenuPanelHD.json', transform_main_menu_console),
    ('data/global/ui/Layouts/Controller/Console/MainMenuButtonRibbonHD.json', transform_main_menu_ribbon_console),
    ('data/global/ui/Layouts/Controller/Console/MainMenuLinksHD.json', transform_main_menu_links_console),
    ('data/global/ui/Layouts/Controller/Console/CharacterSelectPanelHD.json', transform_character_select_console),
    ('data/global/ui/Layouts/Controller/Console/OnlinePlayModeModalHD.json', transform_online_play_mode_modal),
    ('data/global/ui/Layouts/Controller/Console/PlayPanelHD.json', transform_play_panel_console),
    ('data/global/ui/Layouts/CharacterCreatePanelHD.json', transform_char_create_base),
    ('data/global/ui/Layouts/Controller/CharacterCreatePanelHD.json', transform_char_create_controller),
    ('data/global/ui/Layouts/Controller/Console/CharacterCreatePanelHD.json', transform_char_create_console),
    ('data/global/ui/Layouts/Controller/HUDPanelHD.json', transform_hud_panel_controller),
    ('data/global/ui/Layouts/Controller/Console/SettingsPanelHD.json', transform_settings_panel_console),
    ('data/global/ui/Layouts/Controller/PauseLayoutHD.json', transform_pause_layout_controller),
]


TITLE_OFFSCREEN_WIDGETS = {
    'BGSAddressTextBox',
    'EnvironmentSettingsTextBox',
    'BuildVersionTextBox',
}


def transform_title_screen_rg34(doc: dict) -> dict:
    for child in doc.get('children', []):
        nm = widget_name(child)
        if nm in TITLE_OFFSCREEN_WIDGETS:
            f = ensure_fields(child)
            f['visible'] = False
            f['rect'] = {'x': -20000, 'y': -20000, 'width': 0, 'height': 0}
        elif nm == 'BlizzLogo':
            f = ensure_fields(child)
            f['visible'] = True
            f['anchor'] = {'x': 0.5, 'y': 0.42}
            f['rect'] = {'x': -540, 'y': -325, 'scale': 1.8}
            f['filename'] = 'FrontEnd/HD/Final/FrontEnd_Logo'
        elif nm in ('InputPrompt', 'LoadingPrompt'):
            f = ensure_fields(child)
            f['anchor'] = {'x': 0.5, 'y': 0.85}
            f['rect'] = {'x': 0, 'y': 0}
        elif nm == 'Copyright':
            f = ensure_fields(child)
            f['anchor'] = {'x': 0.5, 'y': 0.96}
            f['rect'] = {'x': 0, 'y': 0}
        elif nm == 'LoadingScreen':
            # Enlarge flaming Diablo II Resurrected loading logo 4.4x (scale 0.5 -> 2.2) for 3.4" 720x480 3:2
            offsets = {
                'FullGlow': {'x': -880, 'y': -510, 'scale': 2.2},
                'Logo': {'x': -876, 'y': -475, 'scale': 2.2},
                'ResurrectedText': {'x': -748, 'y': 256, 'scale': 2.2},
                'BottomFlames': {'x': -524, 'y': 335, 'scale': 2.2},
            }
            for sub in child.get('children', []):
                snm = widget_name(sub)
                if snm in offsets:
                    sf = ensure_fields(sub)
                    sf['anchor'] = {'x': 0.5, 'y': 0.5}
                    sf['rect'] = offsets[snm]
    return doc


def transform_logo_menu(doc: dict) -> dict:
    remove_children(doc, {'LogoCamera'})
    remove_children_by_type(doc, {'Camera3DWidget'})
    return doc


def transform_hud_panel_rg34(doc: dict) -> dict:
    f = ensure_fields(doc)
    f['rect'] = {'x': -1384, 'y': -408, 'scale': 0.94}
    return doc


# ---------------------------------------------------------------------------
# 11. Pure-Legacy Visual-Only HD 3D Leaf Pruning (Canary A & B)
# ---------------------------------------------------------------------------

VISUAL_ONLY_COMPONENT_TYPES = {
    'ModelDefinitionComponent',
    'ModelVariationDefinitionComponent',
    'ModelPlatformTierComponent',
    'VfxDefinitionComponent',
    'DecalDefinitionComponent',
    'WallTransparencyComponent',
    'PhysicsClothDefinitionComponent',
    'PhysicsBodyDefinitionComponent',
    'SkeletonDefinitionComponent',
    'TerrainDefinitionComponent',
    'TerrainStampDefinitionComponent',
    'TerrainDecalDefinitionComponent',
    'PrefabPlacementDefinitionComponent',
    'PointLightDefinitionComponent',
    'SpotLightDefinitionComponent',
    'DefaultAttachmentTransformComponent',
}

VISUAL_DEP_KEYS = ('models', 'textures', 'particles', 'skeletons', 'animations', 'physics', 'json')
ALL_VISUAL_DEP_KEYS = (
    'models', 'textures', 'particles', 'skeletons', 'animations', 'physics',
    'json', 'variantdata', 'objecteffects',
)

UNIT_VISUAL_ONLY_COMPONENT_TYPES = VISUAL_ONLY_COMPONENT_TYPES | {
    'UnitPartComponent',
    'DefinitionPreloadComponent',
    'IKComponent',
    'AimLayersComponent',
    'LookAtAnimationControlComponent',
    'FidgetAnimationComponent',
    'TraversalAnimationComponent',
    'EquipmentAnimationLayersComponent',
    'EnableEquipmentAnimationLayerComponent',
    'MoveAnimationSelectComponent',
    'DeadAnimationSpeedOverrideComponent',
    'DamageFXComponent',
    'VariantDefinitionComponent',
    'UnitAttachmentComponent',
    'EntityAttachmentDefinitionComponent',
    'ChangeMeshLayersOnAttachComponent',
    'ObjectEffectDefinitionComponent',
    'OverrideAttachmentTransformComponent',
    'OverrideModelTransparencyComponent',
    'PlayerAttachedItemAnimationComponent',
    'PhysicsApplyForceOnDynamicDefinitionComponent',
}

UI_HD_PRESETS = [
    'data/hd/env/preset/ui/frontendAct2.json',
    'data/hd/env/preset/ui/characterCreate.json',
    'data/hd/env/preset/ui/lobby.json',
]

PRELOAD_UNIT_FILES = [
    'data/hd/global/act_1_preload_units.json',
    'data/hd/global/act_2_preload_units.json',
    'data/hd/global/act_3_preload_units.json',
    'data/hd/global/act_4_preload_units.json',
    'data/hd/global/act_5_preload_units.json',
]

PRELOAD_LIST_FIELDS = ('players', 'monsters', 'objects', 'missiles', 'items', 'roomtiles', 'overlays')

HD_UNIT_SKIP_EXACT = {
    'data/hd/character/monsters.json',
    'data/hd/items/items.json',
    'data/hd/items/uniques.json',
    'data/hd/objects/objects.json',
    'data/hd/overlays/common_dependencies.json',
}


def prune_hd_preset_visuals(doc: dict) -> dict:
    """Prune verified visual-only 3D leaf components & dependencies while preserving
    exact top-level schema, AudioEmitterComponent/AudioEnvironmentOverrideComponent,
    metadata components, and their TransformDefinitionComponent."""
    deps = doc.get('dependencies')
    if isinstance(deps, dict):
        for k in VISUAL_DEP_KEYS:
            if k in deps and isinstance(deps[k], list):
                deps[k] = []

    ents = doc.get('entities')
    if isinstance(ents, list):
        kept = []
        for ent in ents:
            if not isinstance(ent, dict):
                kept.append(ent)
                continue
            comps = ent.get('components')
            if not isinstance(comps, list):
                kept.append(ent)
                continue
            new_comps = [
                c for c in comps
                if not (isinstance(c, dict) and c.get('type') in VISUAL_ONLY_COMPONENT_TYPES)
            ]
            # Keep entity if it has any non-Transform component remaining (e.g. Audio, metadata, unknown)
            has_non_transform = any(
                not isinstance(c, dict) or c.get('type') != 'TransformDefinitionComponent'
                for c in new_comps
            )
            if has_non_transform:
                ent_copy = dict(ent)
                ent_copy['components'] = new_comps
                kept.append(ent_copy)
        doc['entities'] = kept

    terrain = doc.get('terrain')
    if isinstance(terrain, dict) and isinstance(terrain.get('components'), list):
        t_comps = [
            c for c in terrain['components']
            if not (isinstance(c, dict) and c.get('type') in VISUAL_ONLY_COMPONENT_TYPES)
        ]
        terrain['components'] = t_comps

    return doc


def prune_common_dependencies(doc: dict) -> dict:
    deps = doc.get('dependencies')
    if isinstance(deps, dict):
        for k in VISUAL_DEP_KEYS:
            if k in deps and isinstance(deps[k], list):
                deps[k] = []
    return doc


def prune_preload_file(doc: dict) -> dict:
    if not isinstance(doc, dict) or doc.get('type') != 'UnitDefinitionPreloadFile':
        return doc
    deps = doc.get('dependencies')
    if isinstance(deps, dict):
        for k in ALL_VISUAL_DEP_KEYS + ('other',):
            if k in deps and isinstance(deps[k], list):
                deps[k] = []
    for k in PRELOAD_LIST_FIELDS:
        if k in doc and isinstance(doc[k], list):
            doc[k] = []
    return doc


def prune_preload_only_on_unit(doc: dict):
    """Canary C1: strip ONLY DefinitionPreloadComponent lists and their json deps from a UnitDefinition.
    Returns (doc, changed)."""
    if not isinstance(doc, dict) or doc.get('type') != 'UnitDefinition':
        return doc, False
    changed = False
    ents = doc.get('entities')
    if isinstance(ents, list):
        for ent in ents:
            if not isinstance(ent, dict):
                continue
            comps = ent.get('components')
            if not isinstance(comps, list):
                continue
            for c in comps:
                if isinstance(c, dict) and c.get('type') == 'DefinitionPreloadComponent':
                    for k in PRELOAD_LIST_FIELDS:
                        if k in c and isinstance(c[k], list) and c[k]:
                            c[k] = []
                            changed = True
    if not changed:
        return doc, False
    deps = doc.get('dependencies')
    if isinstance(deps, dict) and isinstance(deps.get('json'), list):
        kept_json = []
        for item in deps['json']:
            p = (item.get('path', '') if isinstance(item, dict) else '').lower()
            if p.startswith(('data/hd/missiles/', 'data/hd/overlays/', 'data/hd/character/enemy/')) and not (
                p.endswith('_state_machine.json') or p.endswith('_variant.json')
            ):
                continue
            kept_json.append(item)
        deps['json'] = kept_json
    return doc, True


def prune_hd_overlay(doc: dict) -> dict:
    if not isinstance(doc, dict) or doc.get('type') != 'OverlayDefinition':
        return doc
    deps = doc.get('dependencies')
    if isinstance(deps, dict):
        for k in ALL_VISUAL_DEP_KEYS:
            if k in deps and isinstance(deps[k], list):
                deps[k] = []
    ents = doc.get('entities')
    if isinstance(ents, list):
        kept = []
        for ent in ents:
            if not isinstance(ent, dict):
                kept.append(ent)
                continue
            comps = ent.get('components')
            if not isinstance(comps, list):
                kept.append(ent)
                continue
            new_comps = [
                c for c in comps
                if not (isinstance(c, dict) and c.get('type') in UNIT_VISUAL_ONLY_COMPONENT_TYPES)
            ]
            has_non_transform = any(
                not isinstance(c, dict) or c.get('type') != 'TransformDefinitionComponent'
                for c in new_comps
            )
            if has_non_transform:
                ent_copy = dict(ent)
                ent_copy['components'] = new_comps
                kept.append(ent_copy)
        doc['entities'] = kept
    return doc


def prune_hd_unit(doc: dict) -> dict:
    if not isinstance(doc, dict) or doc.get('type') != 'UnitDefinition':
        return doc
    deps = doc.get('dependencies')
    if isinstance(deps, dict):
        for k in ALL_VISUAL_DEP_KEYS:
            if k in deps and isinstance(deps[k], list):
                deps[k] = []
    ents = doc.get('entities')
    if isinstance(ents, list):
        kept = []
        for ent in ents:
            if not isinstance(ent, dict):
                kept.append(ent)
                continue
            comps = ent.get('components')
            if not isinstance(comps, list):
                kept.append(ent)
                continue
            new_comps = []
            for c in comps:
                if isinstance(c, dict) and c.get('type') in UNIT_VISUAL_ONLY_COMPONENT_TYPES:
                    continue
                if isinstance(c, dict) and c.get('type') == 'UnitRootComponent':
                    rc = dict(c)
                    rc['state_machine_filename'] = ''
                    if 'animations' in rc:
                        rc['animations'] = []
                    new_comps.append(rc)
                else:
                    new_comps.append(c)
            has_non_transform = any(
                not isinstance(c, dict) or c.get('type') != 'TransformDefinitionComponent'
                for c in new_comps
            )
            if has_non_transform:
                ent_copy = dict(ent)
                ent_copy['components'] = new_comps
                kept.append(ent_copy)
        doc['entities'] = kept
    return doc


DROPPED_LOCALES = {
    'zhTW', 'deDE', 'esES', 'frFR', 'itIT', 'plPL',
    'esMX', 'jaJP', 'ptBR', 'ruRU', 'zhCN',
}


def prune_string_table_locales(doc):
    """Strip 11 unused locales from string table arrays, keeping id, Key, enUS, koKR (+ any non-locale metadata)."""
    if not isinstance(doc, list):
        return doc
    out = []
    for entry in doc:
        if isinstance(entry, dict):
            out.append({k: v for k, v in entry.items() if k not in DROPPED_LOCALES})
        else:
            out.append(entry)
    return out


def dedup_shader_pack(raw: bytes, label: str):
    """Deduplicate a SHADSHAD/SHMD/PRM[ shader pack to 1 valid BTCDBTCD record while keeping all
    TXT[/SYM[ symbols and the full N-entry PRM[ offset table (all pointing to offset 0).
    Returns compacted bytes, or None if already <= 1 variant."""
    if len(raw) < 64 or raw[:8] != b'SHADSHAD':
        raise ValueError(f'{label}: not a SHADSHAD pack')
    shmd = raw.find(b'SHMD')
    prm = raw.find(b'PRM[PRM[')
    if shmd < 0 or prm < shmd:
        raise ValueError(f'{label}: missing SHMD/PRM[ chunks')
    count, _v1, hsz, off1, prm_sz = struct.unpack_from('<5I', raw, prm + 8)
    if count <= 1:
        return None
    if off1 != hsz + count * 4:
        raise ValueError(f'{label}: unexpected PRM[ off1=0x{off1:x} != 0x{hsz + count * 4:x}')
    if prm + prm_sz != len(raw):
        raise ValueError(f'{label}: PRM[ size mismatch ({prm + prm_sz} != {len(raw)})')
    off0, off1_rec = struct.unpack_from('<2I', raw, prm + hsz)
    base = prm + off1
    if off0 != 0 or off1_rec <= 0 or base + off1_rec > len(raw):
        raise ValueError(f'{label}: bad record offsets ({off0}, {off1_rec})')
    if raw[base:base + 8] != b'BTCDBTCD':
        raise ValueError(f'{label}: record 0 is not BTCDBTCD')
    rec0 = raw[base:base + off1_rec]
    buf = bytearray(raw[:prm + hsz])
    buf.extend(b'\x00' * (count * 4))
    buf.extend(rec0)
    new_len = len(buf)
    struct.pack_into('<I', buf, 24, new_len)
    struct.pack_into('<I', buf, shmd + 24, new_len - shmd)
    struct.pack_into('<I', buf, prm + 24, new_len - prm)
    assert buf[prm + off1:prm + off1 + 8] == b'BTCDBTCD'
    return bytes(buf)


def prune_texture_desc_cache(doc):
    """Keep only global/bvt/ui/default entries in texture_desc_cache.json (drops 30,964 3D HD thumbnails)."""
    if not isinstance(doc, list):
        return doc
    keep_prefixes = ('data/hd/global/', 'data/hd/bvt/', 'data/hd/ui/')
    return [
        entry for entry in doc
        if isinstance(entry, dict) and (
            entry.get('filename', '').lower().startswith(keep_prefixes)
            or '/default' in entry.get('filename', '').lower()
        )
    ]


def prune_hd_biome(doc: dict) -> dict:
    if not isinstance(doc, dict) or doc.get('type') != 'Biome':
        return doc
    deps = doc.get('dependencies')
    if isinstance(deps, dict):
        for k in ('models', 'textures', 'particles', 'skeletons', 'animations', 'physics', 'other', 'json', 'variantdata', 'objecteffects'):
            if k in deps and isinstance(deps[k], list):
                deps[k] = []
    if 'visualDataFilenames' in doc and isinstance(doc['visualDataFilenames'], list):
        doc['visualDataFilenames'] = []
    ibl = doc.get('iblSettings')
    if isinstance(ibl, dict) and 'cubemapFilename' in ibl:
        ibl['cubemapFilename'] = ''
    # Keep tileMaskFilename intact; replace terrainLayer textures with existing tiny 62-71B CASC defaults
    # so Biome deserialization succeeds cleanly without loading 21+ MB of 3D HD env textures.
    default_tex_map = {
        'Albedo': 'data/hd/vfx/textures/default/black.texture',
        'Noise': 'data/hd/vfx/textures/default/black.texture',
        'GrassTexture': 'data/hd/vfx/textures/default/black.texture',
        'Normal': 'data/hd/bvt/textures/default_nrm.texture',
        'ORM': 'data/hd/bvt/textures/default_thickness.texture',
    }
    for td_key in ('terrainDataUltra', 'terrainDataHigh', 'terrainDataMed', 'terrainDataLow'):
        td = doc.get(td_key)
        if isinstance(td, dict) and isinstance(td.get('terrainLayers'), list):
            for layer in td['terrainLayers']:
                if isinstance(layer, dict):
                    if 'Clutter' in layer and isinstance(layer['Clutter'], list):
                        layer['Clutter'] = []
                    if 'GrassDensity' in layer:
                        layer['GrassDensity'] = 0.0
                    for tk, default_path in default_tex_map.items():
                        if tk in layer and layer[tk]:
                            layer[tk] = default_path
    return doc


def build_mod(
    romfs: str,
    out_dir: str,
    profile: str = 'brick',
    big_logo: bool = False,
    strip_ui_hd: bool = False,
    strip_env_hd: bool = False,
    strip_preload_vfx: bool = False,
    strip_hd_units: bool = False,
    strip_hd_shaders: bool = False,
    strip_unused_locales: bool = False,
    strip_biomes: bool = False,
    strip_tex_desc: bool = False,
) -> None:
    if strip_hd_units:
        strip_preload_vfx = True
    if strip_preload_vfx:
        strip_env_hd = True
    if strip_env_hd:
        strip_ui_hd = True
    use_big_logo = big_logo or (profile == 'rg34')

    transforms = list(TRANSFORMS)
    if strip_unused_locales:
        transforms.append(('data/global/ui/Layouts/globaldata.json', transform_global_data_ko_fonts))
    if use_big_logo or profile == 'rg34':
        transforms = [
            (rel, transform_title_screen_rg34 if (use_big_logo and fn is transform_title_screen)
             else transform_hud_panel_rg34 if (profile == 'rg34' and fn is transform_hud_panel_controller)
             else fn)
            for rel, fn in transforms
        ]
        transforms.append(('data/global/ui/Layouts/LogoMenuPanelHD.json', transform_logo_menu))

    wanted_lower = {rel.lower(): rel for rel, _ in transforms}
    ui_hd_lower = {p.lower(): p for p in UI_HD_PRESETS}
    preload_lower = {p.lower(): p for p in PRELOAD_UNIT_FILES}
    common_dep_rel = 'data/hd/overlays/common_dependencies.json'
    tex_desc_rel = 'data/hd/texture_desc_cache.json'
    manifest_map = {}
    env_preset_entries = []
    overlay_entries = []
    missile_entries = []
    c1_unit_entries = []
    c2_unit_entries = []
    biome_entries = []
    shader_entries = []
    string_entries = []

    c2_prefixes = (
        'data/hd/character/',
        'data/hd/items/',
        'data/hd/objects/',
        'data/hd/roomtiles/',
        'data/hd/env/model/',
        'data/hd/env/foliage/',
        'data/hd/env/cluster/',
        'data/hd/env/special/',
        'data/hd/env/light/',
    )

    for entry in casc.entries(romfs):
        path = entry['path']
        if ':' not in path:
            continue
        rel = path.split(':', 1)[1]
        rl = rel.lower()
        if rl in wanted_lower:
            manifest_map[wanted_lower[rl]] = entry
        if strip_ui_hd and rl in ui_hd_lower:
            manifest_map[ui_hd_lower[rl]] = entry
        if strip_ui_hd and rl == common_dep_rel.lower():
            manifest_map[common_dep_rel] = entry
        if strip_tex_desc and rl == tex_desc_rel:
            manifest_map[tex_desc_rel] = entry
        if strip_env_hd and rl.startswith('data/hd/env/preset/') and rl.endswith('.json'):
            env_preset_entries.append((rel, entry))
        if strip_preload_vfx and rl in preload_lower:
            manifest_map[preload_lower[rl]] = entry
        if strip_preload_vfx and rl.startswith('data/hd/overlays/') and rl.endswith('.json') and rl != common_dep_rel.lower():
            overlay_entries.append((rel, entry))
        if strip_preload_vfx and rl.startswith('data/hd/missiles/') and rl.endswith('.json'):
            missile_entries.append((rel, entry))
        if strip_preload_vfx and not strip_hd_units:
            if (rl.startswith('data/hd/character/player/') or rl.startswith('data/hd/character/enemy/')) and rl.endswith('.json'):
                if rl not in HD_UNIT_SKIP_EXACT and not (rl.endswith('_state_machine.json') or rl.endswith('_variant.json')):
                    c1_unit_entries.append((rel, entry))
        if strip_hd_units and rl.endswith('.json') and rl.startswith(c2_prefixes):
            if (
                rl not in HD_UNIT_SKIP_EXACT
                and not rl.endswith('_state_machine.json')
                and not rl.endswith('_variant.json')
                and not rl.startswith('data/hd/items/dropped_items/')
            ):
                c2_unit_entries.append((rel, entry))
        if strip_biomes and rl.startswith('data/hd/env/biome/') and rl.endswith('.json'):
            biome_entries.append((rel, entry))
        if strip_hd_shaders and rl.startswith('data/hd/shaders/') and 'popcorn' in rl and rl.endswith('.bin') and entry['size'] > 4096:
            shader_entries.append((rel, entry))
        if strip_unused_locales and (rl.startswith('data/local/lng/strings/') or rl.startswith('data/local/lng/strings-legacy/')) and rl.endswith('.json'):
            string_entries.append((rel, entry))

    missing = [rel for rel, _ in transforms if rel not in manifest_map]
    if strip_ui_hd:
        for rel in UI_HD_PRESETS + [common_dep_rel]:
            if rel not in manifest_map:
                missing.append(rel)
    if strip_preload_vfx:
        for rel in PRELOAD_UNIT_FILES:
            if rel not in manifest_map:
                missing.append(rel)
    if missing:
        raise SystemExit(f'Missing {len(missing)} layout(s) in CASC {romfs}:\n  ' + '\n  '.join(missing))

    if os.path.exists(out_dir):
        shutil.rmtree(out_dir)
    os.makedirs(out_dir, exist_ok=True)

    # Write modinfo.json (D2R rejects empty savepath ""; "./" satisfies non-empty check
    # and resolves lexically to save:/ root so existing offline saves stay in save:/)
    modinfo_path = os.path.join(out_dir, 'modinfo.json')
    modinfo = {'name': 'brick', 'savepath': './'}
    with open(modinfo_path, 'w', encoding='utf-8') as f:
        json.dump(modinfo, f, indent=2)
        f.write('\n')

    all_errors = []
    written = [modinfo_path]
    seen_rel = set()
    type_counts = {}

    def emit_compact_json(rel: str, doc: dict, kind: str):
        rl = rel.lower()
        if rl in seen_rel:
            return
        seen_rel.add(rl)
        serialized = json.dumps(doc, separators=(',', ':'), ensure_ascii=False)
        json.loads(serialized)
        dest = os.path.join(out_dir, rel)
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        with open(dest, 'w', encoding='utf-8') as f:
            f.write(serialized)
        written.append(dest)
        type_counts[kind] = type_counts.get(kind, 0) + 1

    for rel, fn in transforms:
        raw = casc.read(romfs, manifest_map[rel])
        doc = loads_d2r_json(raw, rel)
        transformed = fn(doc)

        # Validate navigation & defaultWidget integrity
        all_errors.extend(validate_navigation(transformed, rel))

        # Serialize strictly and re-parse to guarantee valid JSON
        serialized = json.dumps(transformed, indent=2, ensure_ascii=False) + '\n'
        json.loads(serialized)

        dest = os.path.join(out_dir, rel)
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        with open(dest, 'w', encoding='utf-8') as f:
            f.write(serialized)
        written.append(dest)
        seen_rel.add(rel.lower())

    pruned_hd_count = 0
    if strip_ui_hd:
        # Prune common_dependencies.json
        raw = casc.read(romfs, manifest_map[common_dep_rel])
        doc = prune_common_dependencies(loads_d2r_json(raw, common_dep_rel))
        emit_compact_json(common_dep_rel, doc, 'CommonDeps')
        pruned_hd_count += 1

        # Decide which env/preset JSONs to prune (UI-only vs all Acts 1-5)
        targets = env_preset_entries if strip_env_hd else [(rel, manifest_map[rel]) for rel in UI_HD_PRESETS]
        for rel, entry in targets:
            if rel.lower() in seen_rel:
                continue
            raw = casc.read(romfs, entry)
            doc = prune_hd_preset_visuals(loads_d2r_json(raw, rel))
            emit_compact_json(rel, doc, 'EnvPreset')
            pruned_hd_count += 1

    if strip_preload_vfx:
        for rel in PRELOAD_UNIT_FILES:
            raw = casc.read(romfs, manifest_map[rel])
            doc = prune_preload_file(loads_d2r_json(raw, rel))
            emit_compact_json(rel, doc, 'PreloadFile')
            pruned_hd_count += 1

        for rel, entry in overlay_entries:
            if rel.lower() in seen_rel:
                continue
            doc = loads_d2r_json(casc.read(romfs, entry), rel)
            if isinstance(doc, dict) and doc.get('type') == 'OverlayDefinition':
                emit_compact_json(rel, prune_hd_overlay(doc), 'OverlayDefinition')
                pruned_hd_count += 1

        for rel, entry in missile_entries:
            if rel.lower() in seen_rel:
                continue
            doc = loads_d2r_json(casc.read(romfs, entry), rel)
            if isinstance(doc, dict) and doc.get('type') == 'UnitDefinition':
                emit_compact_json(rel, prune_hd_unit(doc), 'MissileUnit')
                pruned_hd_count += 1

        if not strip_hd_units:
            for rel, entry in c1_unit_entries:
                if rel.lower() in seen_rel:
                    continue
                doc = loads_d2r_json(casc.read(romfs, entry), rel)
                doc, changed = prune_preload_only_on_unit(doc)
                if changed:
                    emit_compact_json(rel, doc, 'UnitPreloadOnly')
                    pruned_hd_count += 1

    if strip_hd_units:
        for rel, entry in c2_unit_entries:
            if rel.lower() in seen_rel:
                continue
            doc = loads_d2r_json(casc.read(romfs, entry), rel)
            if not isinstance(doc, dict):
                continue
            dtype = doc.get('type')
            if dtype == 'UnitDefinition':
                emit_compact_json(rel, prune_hd_unit(doc), 'UnitDefinition')
                pruned_hd_count += 1
            elif dtype == 'Prefab':
                emit_compact_json(rel, prune_hd_preset_visuals(doc), 'Prefab')
                pruned_hd_count += 1
            elif dtype == 'OverlayDefinition':
                emit_compact_json(rel, prune_hd_overlay(doc), 'OverlayDefinition')
                pruned_hd_count += 1
            elif dtype == 'Biome':
                emit_compact_json(rel, prune_hd_biome(doc), 'Biome')
                pruned_hd_count += 1

    if strip_biomes:
        for rel, entry in biome_entries:
            if rel.lower() in seen_rel:
                continue
            doc = loads_d2r_json(casc.read(romfs, entry), rel)
            if isinstance(doc, dict) and doc.get('type') == 'Biome':
                emit_compact_json(rel, prune_hd_biome(doc), 'Biome')
                pruned_hd_count += 1

    if strip_tex_desc and tex_desc_rel in manifest_map:
        doc = loads_d2r_json(casc.read(romfs, manifest_map[tex_desc_rel]), tex_desc_rel)
        emit_compact_json(tex_desc_rel, prune_texture_desc_cache(doc), 'TexDescCache')
        pruned_hd_count += 1

    if strip_unused_locales:
        for rel, entry in string_entries:
            if rel.lower() in seen_rel:
                continue
            doc = loads_d2r_json(casc.read(romfs, entry), rel)
            emit_compact_json(rel, prune_string_table_locales(doc), 'StringTable')
            pruned_hd_count += 1

    if strip_hd_shaders:
        for rel, entry in shader_entries:
            if rel.lower() in seen_rel:
                continue
            raw = casc.read(romfs, entry)
            compacted = dedup_shader_pack(raw, rel)
            if compacted is not None:
                seen_rel.add(rel.lower())
                dest = os.path.join(out_dir, rel)
                os.makedirs(os.path.dirname(dest), exist_ok=True)
                with open(dest, 'wb') as f:
                    f.write(compacted)
                written.append(dest)
                type_counts['PopcornShader'] = type_counts.get('PopcornShader', 0) + 1
                pruned_hd_count += 1

    if all_errors:
        raise SystemExit('Validation failed:\n  ' + '\n  '.join(all_errors))

    summary = ', '.join(f'{k}={v}' for k, v in sorted(type_counts.items()))
    print(
        f'Generated {len(written)} files in {out_dir} '
        f'(profile={profile}, pruned_hd={pruned_hd_count} [{summary}], 0 validation errors).'
    )


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        '--romfs',
        default=os.path.join(REPO_ROOT, 'game', 'update', 'romfs'),
        help='Path to game/update/romfs directory (default: %(default)s)',
    )
    ap.add_argument(
        '--out',
        default=os.path.join(REPO_ROOT, 'brick-mod', 'mods', 'brick', 'brick.mpq'),
        help='Output mod directory (default: %(default)s)',
    )
    ap.add_argument(
        '--profile',
        choices=('brick', 'rg34'),
        default='brick',
        help='Target device UI profile (default: %(default)s)',
    )
    ap.add_argument(
        '--big-logo',
        action='store_true',
        help='Enlarge LoadingScreen logo 4.4x, show FrontEnd_Logo on Press-A, hide version text, remove LogoCamera',
    )
    ap.add_argument(
        '--strip-ui-hd',
        action='store_true',
        help='Canary A: prune visual-only 3D HD leaves from UI presets & common_dependencies',
    )
    ap.add_argument(
        '--strip-env-hd',
        action='store_true',
        help='Canary B (implies --strip-ui-hd): prune visual-only 3D HD leaves from all env/preset JSONs',
    )
    ap.add_argument(
        '--strip-preload-vfx',
        action='store_true',
        help='Canary C1 (implies --strip-env-hd): prune act preload lists, overlays, missiles, and unit DefinitionPreloadComponents',
    )
    ap.add_argument(
        '--strip-hd-units',
        action='store_true',
        help='Canary C2 (implies --strip-preload-vfx): prune visual-only 3D leaves from HD units, items, objects, prefabs, and biomes',
    )
    ap.add_argument(
        '--strip-hd-shaders',
        action='store_true',
        help='Wave 4A: deduplicate 23 dead PopcornFX 3D shader packs (111.5 MB -> ~0.12 MB)',
    )
    ap.add_argument(
        '--strip-unused-locales',
        action='store_true',
        help='Wave 4A: keep only Korean+English fonts (globaldata.json) and enUS/koKR string tables',
    )
    ap.add_argument(
        '--strip-biomes',
        action='store_true',
        help='Wave 4A: prune 58 HD Biome JSONs using tiny CASC default textures (cuts ~21.7 MB env loads)',
    )
    ap.add_argument(
        '--strip-tex-desc',
        action='store_true',
        help='Wave 4A: slim texture_desc_cache.json from 31,072 -> ~110 entries (20.1 MB -> ~0.07 MB)',
    )
    ap.add_argument(
        '--wave4-fast',
        action='store_true',
        help='Wave 4A full preset: implies --strip-hd-units --strip-hd-shaders --strip-unused-locales --strip-biomes --strip-tex-desc',
    )
    args = ap.parse_args(argv)
    if args.wave4_fast:
        args.strip_hd_units = True
        args.strip_hd_shaders = True
        args.strip_unused_locales = True
        args.strip_biomes = True
        args.strip_tex_desc = True
    build_mod(
        args.romfs,
        args.out,
        profile=args.profile,
        big_logo=args.big_logo,
        strip_ui_hd=args.strip_ui_hd,
        strip_env_hd=args.strip_env_hd,
        strip_preload_vfx=args.strip_preload_vfx,
        strip_hd_units=args.strip_hd_units,
        strip_hd_shaders=args.strip_hd_shaders,
        strip_unused_locales=args.strip_unused_locales,
        strip_biomes=args.strip_biomes,
        strip_tex_desc=args.strip_tex_desc,
    )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
