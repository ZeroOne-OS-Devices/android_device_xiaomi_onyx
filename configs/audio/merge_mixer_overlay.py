#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
# SPDX-License-Identifier: Apache-2.0
"""Merge Xiaomi's static mixer overlay into the common mixer paths.

The stock PAL applies odm/etc/audio/sku_tuna/mixer_paths_overlay_static.xml on top of
mixer_paths_tuna_mtp.xml at runtime (it holds the speaker paths and the aw882xx/sia91xx amp
controls). The source PAL reads one mixer paths file only, so ship the merged result.

Rules, from the overlay's own header:
  - a top-level <ctl> overrides the default of the same name in the common file (or is added),
  - a top-level <path> replaces the path of the same name in the common file.

Regenerate with:
  merge_mixer_overlay.py \\
      vendor/xiaomi/onyx/proprietary/odm/etc/audio/sku_tuna/mixer_paths_tuna_mtp.xml \\
      vendor/xiaomi/onyx/proprietary/odm/etc/audio/sku_tuna/mixer_paths_overlay_static.xml \\
      device/xiaomi/onyx/configs/audio/mixer_paths_tuna_mtp.xml
"""

import sys
import xml.etree.ElementTree as ET


def forward_refs(root):
    """Nested <path name="x"/> references to paths defined later in the file."""
    refs, defined = set(), set()
    for e in root:
        if e.tag != "path":
            continue
        for sub in e.iter("path"):
            if sub is not e and sub.get("name") not in defined:
                refs.add((e.get("name"), sub.get("name")))
        defined.add(e.get("name"))
    return refs


def main(base_path, overlay_path, out_path):
    base = ET.parse(base_path).getroot()
    overlay = ET.parse(overlay_path).getroot()
    # The common file already has some (audio_route logs and skips them); only refuse new ones
    known_refs = forward_refs(base)

    ctls = {e.get("name"): e for e in base if e.tag == "ctl"}
    paths = {e.get("name"): i for i, e in enumerate(base) if e.tag == "path"}
    last_ctl = max(i for i, e in enumerate(base) if e.tag == "ctl")

    for e in overlay:
        if e.tag == "ctl":
            name = e.get("name")
            if name in ctls:
                ctls[name].attrib.update(e.attrib)
            else:
                # New defaults go after the existing ones, before the first path
                last_ctl += 1
                base.insert(last_ctl, e)
                ctls[name] = e
                paths = {p.get("name"): i for i, p in enumerate(base) if p.tag == "path"}
        elif e.tag == "path":
            name = e.get("name")
            if name not in paths:
                sys.exit(f"overlay path {name!r} is not in {base_path}")
            base[paths[name]] = e

    # audio_route resolves a nested <path name="x"/> when it parses it, so x must come first
    for path, sub in sorted(forward_refs(base) - known_refs):
        sys.exit(f"path {path!r} uses {sub!r} before it is defined")

    ET.indent(base, space="    ")
    ET.ElementTree(base).write(out_path, encoding="ISO-8859-1", xml_declaration=True)


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(f"usage: {sys.argv[0]} <mixer_paths.xml> <overlay_static.xml> <out.xml>")
    main(*sys.argv[1:])
