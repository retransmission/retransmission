---
name: retransmission-localization
description: Trace and verify Retransmission UI strings, translation placeholders, plurals and localized layout in macOS, GTK or Qt.
---

# Check a localized change

Find the call site and the owning target, table and context. A matching
English phrase in another dialog may carry a different meaning. Check
[translation guidance](../../../docs/Translating.md) before changing
translated catalogs. Keep unrelated catalog churn out of the patch.

- GTK and Qt use PO and TS catalogs respectively. Compare each plural
  form with its source and preserve named format arguments and compatible
  format specifications. A singular translation may omit a count.
  Run `python3 release/find-broken-translations.py` from the repository
  root with the changed PO or TS paths, or omit paths for all catalogs.
- For macOS, distinguish the app from Quick Look and check the lookup
  key, translator comment and argument order. Use positional specifiers
  when a translation reorders arguments. Run `plutil -lint` on changed
  strings files. Check argument types separately because syntax validation
  cannot establish that the call and translation agree.

Verify the actual dialog in the affected language if available. Check
zero, one and several items for counts and long labels at narrow widths.
Report catalog checks and observed UI results separately.
