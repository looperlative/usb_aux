#!/usr/bin/env python3
# Copyright (C) 2026 Robert Amstadt
# SPDX-License-Identifier: GPL-3.0-only
"""Load an LV2 bundle with lilv and check it the way the device will.

    python3 tools/verify-bundle.py build-mod/lv2/usb_aux.lv2

This is the only check in the build that exercises the real discovery path.
mod-host and mod-ui both build a lilv world at process start and find plugins
through it, so a bundle that lilv cannot read is a bundle that silently does not
appear in the plugin browser - no error, no log line, just a missing pedal.
Turtle that "looks fine" and a modgui whose paths do not resolve both fail
exactly that way.

Driven through ctypes against liblilv-0.so.0 because Debian ships the runtime
library but no Python bindings. Only the ~20 entry points used below are
declared; nothing here is built for or run on the device.

Checks:
  * the bundle parses and declares exactly the expected plugin URI
  * port count, and every port's index / symbol / name / direction / type
  * that there are NO audio output ports - this pedal is a sink, and an output
    port sneaking back in would change what it is
  * control-port default, minimum and maximum
  * the enabled port carries lv2:designation lv2:enabled - mod-host finds it by
    designation alone, and without it a bypass goes back to mod-host skipping
    run(), which starves the USB device into an xrun and a resync on every
    toggle
  * a modgui:gui block exists and every file it points at is present in the
    bundle (mod-ui drops the pedal UI and falls back to sliders otherwise)
  * modgui:monitoredOutputs names every port in MONITORED_OUTPUTS - the only
    route an output control port has to the browser
  * the icon template's Mustache sections balance - see the comment on
    mustache_section_errors(), which is the one check here that guards a
    failure the server never sees at all

Exit status is 0 only if everything passes.
"""

import ctypes
import re
import os
import sys

LV2_CORE = "http://lv2plug.in/ns/lv2core#"
MODGUI = "http://moddevices.com/ns/modgui#"
RDFS = "http://www.w3.org/2000/01/rdf-schema#"

# index, symbol, name, direction, type
#
# Control ports first, audio last. A modgui:port block's lv2:index is the index
# among the INPUT control ports, so this ordering makes it equal to the
# lv2:index in the DSP TTL - checking the order here is what keeps that true.
#
# Note what is NOT here: any audio output port. The pedal is a sink.
EXPECTED_PORTS = [
    (0,  "enabled",     "Enabled",     "input",  "control"),
    (1,  "latency_ms",  "Latency",     "input",  "control"),
    (2,  "aux1_status", "AUX1 Status", "output", "control"),
    (3,  "aux2_status", "AUX2 Status", "output", "control"),
    (4,  "aux1_ppm",    "AUX1 Drift",  "output", "control"),
    (5,  "aux2_ppm",    "AUX2 Drift",  "output", "control"),
    (6,  "glitches",    "Glitches",    "output", "control"),
    (7,  "aux1_l",      "AUX1 Left",   "input",  "audio"),
    (8,  "aux1_r",      "AUX1 Right",  "input",  "audio"),
    (9,  "aux2_l",      "AUX2 Left",   "input",  "audio"),
    (10, "aux2_r",      "AUX2 Right",  "input",  "audio"),
]

# symbol -> (default, minimum, maximum).
EXPECTED_RANGES = {
    "enabled":     (1.0, 0.0, 1.0),
    "latency_ms":  (10.0, 5.0, 100.0),
    "aux1_status": (0.0, 0.0, 3.0),
    "aux2_status": (0.0, 0.0, 3.0),
    "aux1_ppm":    (0.0, -1000.0, 1000.0),
    "aux2_ppm":    (0.0, -1000.0, 1000.0),
    "glitches":    (0.0, 0.0, 1000000.0),
}

# Every plugin the bundle is expected to declare: (uri, ports, ranges). The
# count is checked too, so a plugin that silently vanishes from manifest.ttl -
# which on the device just means one fewer pedal in the browser - fails here.
PLUGINS = [
    ("http://looperlative.com/plugins/usb_aux", EXPECTED_PORTS, EXPECTED_RANGES),
]

# The symbol mod-host must find by lv2:designation lv2:enabled.
ENABLED_PORT = "enabled"

# modgui predicates whose object is a file that must exist in the bundle.
MODGUI_FILES = ["iconTemplate", "stylesheet", "javascript", "screenshot", "thumbnail"]

# Output control ports that must appear in modgui:monitoredOutputs. mod-ui only
# issues monitor_output for what is listed there, so a port left out simply
# never reaches the browser and its part of the pedal face never moves.
MONITORED_OUTPUTS = ["aux1_status", "aux2_status", "aux1_ppm", "aux2_ppm", "glitches"]


def load_lilv():
    for name in ("liblilv-0.so.0", "liblilv-0.so", "liblilv.so"):
        try:
            return ctypes.CDLL(name)
        except OSError:
            continue
    sys.exit("could not load liblilv (apt install liblilv-0-0)")


lilv = load_lilv()

P = ctypes.c_void_p
CP = ctypes.c_char_p

_SIGS = [
    ("lilv_world_new", [], P),
    ("lilv_world_free", [P], None),
    ("lilv_world_load_bundle", [P, P], None),
    ("lilv_world_get_all_plugins", [P], P),
    ("lilv_world_find_nodes", [P, P, P, P], P),
    ("lilv_new_uri", [P, CP], P),
    ("lilv_new_file_uri", [P, CP, CP], P),
    ("lilv_node_free", [P], None),
    ("lilv_node_as_string", [P], CP),
    ("lilv_node_as_uri", [P], CP),
    ("lilv_node_as_float", [P], ctypes.c_float),
    ("lilv_node_is_uri", [P], ctypes.c_bool),
    ("lilv_plugins_get_by_uri", [P, P], P),
    ("lilv_plugins_size", [P], ctypes.c_uint),
    ("lilv_plugin_get_uri", [P], P),
    ("lilv_plugin_get_num_ports", [P], ctypes.c_uint),
    ("lilv_plugin_get_port_by_index", [P, ctypes.c_uint], P),
    ("lilv_plugin_get_port_by_designation", [P, P, P], P),
    ("lilv_port_get_symbol", [P, P], P),
    ("lilv_port_get_name", [P, P], P),
    ("lilv_port_is_a", [P, P, P], ctypes.c_bool),
    ("lilv_port_has_property", [P, P, P], ctypes.c_bool),
    ("lilv_port_get_range", [P, P, P, P, P], None),
    ("lilv_nodes_size", [P], ctypes.c_uint),
    ("lilv_nodes_begin", [P], P),
    ("lilv_nodes_get", [P, P], P),
    ("lilv_nodes_next", [P, P], P),
    ("lilv_nodes_is_end", [P, P], ctypes.c_bool),
    ("lilv_nodes_free", [P], None),
]

for _name, _args, _res in _SIGS:
    _fn = getattr(lilv, _name)
    _fn.argtypes = _args
    _fn.restype = _res


class Report:
    def __init__(self):
        self.failures = 0

    def check(self, ok, label, detail=""):
        if ok:
            print("  PASS  %s" % label)
        else:
            self.failures += 1
            print("  FAIL  %s%s" % (label, ("  <- " + detail) if detail else ""))
        return ok


def node_str(node):
    if not node:
        return None
    return lilv.lilv_node_as_string(node).decode()


def nodes_to_list(nodes):
    out = []
    if not nodes:
        return out
    it = lilv.lilv_nodes_begin(nodes)
    while not lilv.lilv_nodes_is_end(nodes, it):
        out.append(lilv.lilv_nodes_get(nodes, it))
        it = lilv.lilv_nodes_next(nodes, it)
    return out


def verify(bundle_path):
    bundle_path = os.path.abspath(bundle_path)
    if not os.path.isdir(bundle_path):
        sys.exit("not a directory: %s" % bundle_path)

    rep = Report()
    world = lilv.lilv_world_new()

    # lilv wants a directory URI with a trailing slash.
    uri_node = lilv.lilv_new_file_uri(world, None, (bundle_path + "/").encode())
    lilv.lilv_world_load_bundle(world, uri_node)

    plugins = lilv.lilv_world_get_all_plugins(world)
    count = lilv.lilv_plugins_size(plugins)
    rep.check(count == len(PLUGINS),
              "bundle declares exactly %d plugins" % len(PLUGINS),
              "lilv found %d" % count)

    classes = {
        "input": lilv.lilv_new_uri(world, (LV2_CORE + "InputPort").encode()),
        "output": lilv.lilv_new_uri(world, (LV2_CORE + "OutputPort").encode()),
        "control": lilv.lilv_new_uri(world, (LV2_CORE + "ControlPort").encode()),
        "audio": lilv.lilv_new_uri(world, (LV2_CORE + "AudioPort").encode()),
    }
    for uri, expected_ports, expected_ranges in PLUGINS:
        print()
        print("  %s" % uri)
        verify_plugin(world, plugins, rep, classes,
                      uri, expected_ports, expected_ranges)

    lilv.lilv_world_free(world)
    return rep.failures


def verify_plugin(world, plugins, rep, classes,
                  plugin_uri, expected_ports, expected_ranges):
    want = lilv.lilv_new_uri(world, plugin_uri.encode())
    plugin = lilv.lilv_plugins_get_by_uri(plugins, want)
    if not rep.check(bool(plugin), "plugin URI is discoverable",
                     "lilv parsed the bundle but not this URI"):
        return

    # --- ports -------------------------------------------------------------
    n_ports = lilv.lilv_plugin_get_num_ports(plugin)
    rep.check(n_ports == len(expected_ports), "port count is %d" % len(expected_ports),
              "found %d" % n_ports)

    for index, symbol, name, direction, kind in expected_ports:
        if index >= n_ports:
            rep.check(False, "port %d (%s) exists" % (index, symbol))
            continue
        port = lilv.lilv_plugin_get_port_by_index(plugin, index)
        got_symbol = node_str(lilv.lilv_port_get_symbol(plugin, port))
        got_name = node_str(lilv.lilv_port_get_name(plugin, port))
        is_dir = lilv.lilv_port_is_a(plugin, port, classes[direction])
        is_kind = lilv.lilv_port_is_a(plugin, port, classes[kind])

        rep.check(got_symbol == symbol, "port %d symbol is '%s'" % (index, symbol),
                  "got '%s'" % got_symbol)
        rep.check(got_name == name, "port %d name is '%s'" % (index, name),
                  "got '%s'" % got_name)
        rep.check(is_dir and is_kind,
                  "port %d is a %s %s port" % (index, direction, kind))

        if symbol in expected_ranges:
            d = P()
            lo = P()
            hi = P()
            lilv.lilv_port_get_range(plugin, port,
                                     ctypes.byref(d), ctypes.byref(lo), ctypes.byref(hi))
            got = tuple(
                round(lilv.lilv_node_as_float(n), 4) if n else None for n in (d, lo, hi)
            )
            rep.check(got == expected_ranges[symbol],
                      "port %d range (default, min, max) is %s"
                      % (index, expected_ranges[symbol]),
                      "got %s" % (got,))

    # --- the pedal is a sink -----------------------------------------------
    # Checked by walking every port rather than by trusting EXPECTED_PORTS not
    # to list one: the point is to catch an output port ADDED to the TTL, which
    # a table of expected ports says nothing about.
    audio_outs = []
    for index in range(n_ports):
        port = lilv.lilv_plugin_get_port_by_index(plugin, index)
        if (lilv.lilv_port_is_a(plugin, port, classes["audio"])
                and lilv.lilv_port_is_a(plugin, port, classes["output"])):
            audio_outs.append(node_str(lilv.lilv_port_get_symbol(plugin, port)))

    rep.check(not audio_outs, "no audio output ports",
              "found %s - this pedal is a sink and inserting it in a chain "
              "would mute it" % audio_outs)

    # --- the enabled port -------------------------------------------------
    # Looked up the way mod-host looks it up (effects.c, by designation on an
    # input port), so a typo in the designation fails here and not as a bypass
    # that quietly starves the USB device.
    designation = lilv.lilv_new_uri(world, (LV2_CORE + "enabled").encode())
    enabled = lilv.lilv_plugin_get_port_by_designation(
        plugin, classes["input"], designation)
    got = node_str(lilv.lilv_port_get_symbol(plugin, enabled)) if enabled else None
    rep.check(got == ENABLED_PORT,
              "lv2:enabled designates the '%s' port" % ENABLED_PORT,
              "found %s - mod-host would skip run() on bypass" % got)

    subject = lilv.lilv_plugin_get_uri(plugin)

    feat_pred = lilv.lilv_new_uri(world, (LV2_CORE + "optionalFeature").encode())
    feats = [node_str(n) for n in
             nodes_to_list(lilv.lilv_world_find_nodes(world, subject, feat_pred, None))]
    rep.check(LV2_CORE + "hardRTCapable" in feats,
              "declares lv2:hardRTCapable")

    # --- modgui ------------------------------------------------------------
    # modgui.ttl is pulled in through the manifest's rdfs:seeAlso, so if this
    # block is missing the seeAlso is wrong even though the plugin itself loads.
    gui_pred = lilv.lilv_new_uri(world, (MODGUI + "gui").encode())
    guis = nodes_to_list(lilv.lilv_world_find_nodes(world, subject, gui_pred, None))

    if not rep.check(len(guis) == 1, "exactly one modgui:gui block",
                     "found %d - check rdfs:seeAlso <modgui.ttl> in manifest.ttl"
                     % len(guis)):
        return

    gui = guis[0]
    templates = {}
    for key in MODGUI_FILES + ["resourcesDirectory"]:
        pred = lilv.lilv_new_uri(world, (MODGUI + key).encode())
        vals = nodes_to_list(lilv.lilv_world_find_nodes(world, gui, pred, None))
        if not rep.check(len(vals) == 1, "modgui:%s is declared" % key,
                         "found %d values" % len(vals)):
            continue
        target = node_str(vals[0])
        # lilv resolves these to absolute file: URIs.
        path = target[7:] if target.startswith("file://") else target
        if rep.check(os.path.exists(path),
                     "modgui:%s resolves to a file in the bundle" % key,
                     "missing: %s" % path):
            templates[key] = path

    # --- monitored outputs --------------------------------------------------
    mon_pred = lilv.lilv_new_uri(world, (MODGUI + "monitoredOutputs").encode())
    sym_pred = lilv.lilv_new_uri(world, (LV2_CORE + "symbol").encode())
    monitored = []
    for entry in nodes_to_list(lilv.lilv_world_find_nodes(world, gui, mon_pred, None)):
        for sym in nodes_to_list(
                lilv.lilv_world_find_nodes(world, entry, sym_pred, None)):
            monitored.append(node_str(sym))

    for symbol in MONITORED_OUTPUTS:
        rep.check(symbol in monitored,
                  "modgui:monitoredOutputs lists '%s'" % symbol,
                  "found %s - an unlisted output port never reaches the browser"
                  % monitored)

    # --- the icon template's Mustache sections balance ---------------------
    for key in ("iconTemplate", "settingsTemplate"):
        if key in templates:
            bad = mustache_section_errors(templates[key])
            rep.check(not bad, "modgui:%s Mustache sections balance" % key,
                      "; ".join(bad))


# Mustache tags, with triple-stache stripped first so {{{ns}}} is not mistaken
# for a tag named "{ns".
_TRIPLE = re.compile(r"\{\{\{.*?\}\}\}", re.S)
_TAG = re.compile(r"\{\{([#^/&!>]?)\s*(.*?)\s*\}\}", re.S)


def mustache_section_errors(path):
    """Return a list of section-balance problems in a Mustache template.

    Worth a build gate because the failure is completely silent. Mustache has no
    host-side notion of a comment - it parses the entire file, HTML comments
    included - so a section tag written as prose inside an <!-- --> opens a
    section that is never closed. Mustache.render() then throws in the browser,
    mod-ui cannot build the pedal icon, and the plugin simply refuses to be
    dragged onto the pedalboard. Nothing reaches the server: no request, no log
    line, nothing in mod-host.log, and every server-side check still passes.
    """
    with open(path, encoding="utf-8", errors="replace") as fh:
        text = _TRIPLE.sub("", fh.read())

    stack = []
    errors = []
    for kind, name in _TAG.findall(text):
        if kind in ("#", "^"):
            stack.append(name)
        elif kind == "/":
            if not stack:
                errors.append("{{/%s}} closes a section that was never opened" % name)
            elif stack[-1] != name:
                errors.append("{{/%s}} closes while {{#%s}} is still open"
                              % (name, stack[-1]))
            else:
                stack.pop()
    for name in stack:
        errors.append("{{#%s}} is never closed" % name)
    return errors


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: verify-bundle.py <bundle.lv2>")
    print("Verifying %s with lilv:" % sys.argv[1])
    failures = verify(sys.argv[1])
    print()
    print()
    if failures:
        print("%d check(s) FAILED" % failures)
        return 1
    print("all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
