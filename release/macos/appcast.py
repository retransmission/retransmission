"""Prepare the signed Sparkle feed and new patches for one GitHub release."""

import json
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import xml.etree.ElementTree as ET

SPARKLE = "http://www.andymatuschak.org/xml-namespaces/sparkle"
NS = {"sparkle": SPARKLE}
ET.register_namespace("sparkle", SPARKLE)
ASSET = "Retransmission-macos-universal.zip"
DOWNLOADS = "https://github.com/retransmission/retransmission/releases/download/"
HOST = "https://update.retransmission.org/"
ARCHIVES = Path("archives")
OUTPUT = Path("feed")


def version(value):
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", value):
        sys.exit(f"Invalid bundle version: {value}")
    return tuple(map(int, value.split(".")))


def build(item):
    return version(item.findtext("sparkle:version", "", NS))


def channel(item):
    return item.findtext("sparkle:channel", "stable", NS)


def main():
    key = os.environ.pop("SPARKLE_PRIVATE_KEY").strip().encode()
    if not key:
        sys.exit("Missing Sparkle signing key")

    def sparkle(tool, *args):
        subprocess.run([Path("bin") / tool, "--ed-key-file", "-", *args], input=key, check=True)

    def verify(path, enclosure):
        # generate_appcast can succeed without signing if the app embeds a different key.
        signature = enclosure.get(f"{{{SPARKLE}}}edSignature")
        if not signature:
            sys.exit(f"Missing signature for {path}. Check SUPublicEDKey against the publishing key.")
        sparkle("sign_update", "--verify", path, signature)

    release = json.loads(Path("release.json").read_text())
    tag = release["tag_name"]
    name = tag.removeprefix("v")
    beta = release["prerelease"]
    target = "beta" if beta else "stable"
    with open("product/Retransmission.app/Contents/Info.plist", "rb") as f:
        app = plistlib.load(f)
    if release["draft"] or name != app["CFBundleShortVersionString"] or beta != ("-beta." in name):
        sys.exit("The release tag or prerelease flag does not match the app")
    if app["SUFeedURL"] != HOST + "appcast.xml" or not app["SUPublicEDKey"]:
        sys.exit("Unexpected Sparkle configuration")

    current = version(app["CFBundleVersion"])
    previous = Path("previous.xml")
    history = []
    if previous.exists():
        sparkle("sign_update", "--verify", previous)
        history = ET.parse(previous).findall("./channel/item")
        for item in history:
            if build(item) == current or (channel(item) == target and build(item) > current):
                sys.exit(f"Duplicate or older build: {app['CFBundleVersion']}")

    if os.environ["DELTAS"] == "true":
        eligible = [i for i in history if build(i) < current and channel(i) in ("stable", target)]
        for item in sorted(eligible, key=build, reverse=True)[:3]:
            enclosure = item.find("enclosure")
            url = enclosure.attrib["url"]
            if not url.startswith(DOWNLOADS) or not url.endswith("/" + ASSET):
                sys.exit(f"Unexpected archive URL: {url}")
            path = ARCHIVES / (item.findtext("sparkle:version", namespaces=NS) + ".zip")
            subprocess.run(["curl", "-fsSL", url, "-o", path], check=True)
            verify(path, enclosure)

    archive = ARCHIVES / ASSET
    if release["body"]:
        archive.with_suffix(".md").write_text(release["body"])
    prefix = DOWNLOADS + tag + "/"
    # Generate only the new entry. Sparkle would otherwise rewrite old URLs using the new tag.
    sparkle("generate_appcast", "--versions", app["CFBundleVersion"], "--embed-release-notes",
            "--download-url-prefix", prefix, "--maximum-deltas", "3",
            *(["--channel", "beta"] if beta else []), ARCHIVES)
    tree = ET.parse(ARCHIVES / "appcast.xml")
    entry, = tree.findall("./channel/item")
    full = entry.find("enclosure")
    if build(entry) != current or channel(entry) != target or full.get("url") != prefix + ASSET:
        sys.exit("Unexpected update version, channel or download URL")
    verify(archive, full)

    OUTPUT.mkdir()
    for patch in entry.findall("sparkle:deltas/enclosure", NS):
        filename = patch.attrib["url"].split("/")[-1]
        if not filename.endswith(".delta"):
            sys.exit("Invalid patch filename")
        verify(ARCHIVES / filename, patch)
        (ARCHIVES / filename).rename(OUTPUT / filename)
        patch.set("url", HOST + filename)

    items = sorted([entry, *history], key=build, reverse=True)
    rss_channel = tree.find("channel")
    rss_channel.remove(entry)
    rss_channel.extend(items)
    feed = OUTPUT / "appcast.xml"
    tree.write(feed, encoding="utf-8", xml_declaration=True)
    sparkle("sign_update", feed)
    sparkle("sign_update", "--verify", feed)


if __name__ == "__main__":
    main()
