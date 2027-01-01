# Native macOS client

- Build the Retransmission scheme in `Retransmission.xcodeproj` from the
  repository root. Check `macosx/Configs/` for existing settings before
  editing the project file. Keep app and Quick Look settings in their
  respective target configurations.
- Follow the lifetime of the core session when changing callbacks.
  In `App/Controller.mm`, a stats reply queued for the main thread can
  arrive after shutdown. Check ownership again when the callback runs.
  Keep AppKit updates on the main thread.
- Check localized strings in the relevant target and table. Preserve
  format argument types and translator context. Test long labels at the
  smallest supported window size.
- Use isolated settings and disposable torrents for GUI checks.
  `RETRANSMISSION_HOME` selects the core directory. The app also uses
  NSUserDefaults and can import settings on first launch.
- For selection-dependent actions, exercise empty, single and multiple
  selections. Verify the visible result after a refresh. For a build
  graph change, check both incremental builds and configuration switches.
