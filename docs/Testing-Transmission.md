# Testing a pull request

To test a specific change, download a build from the pull request's
[Sanity workflow](../.github/workflows/actions.yml).

## Find a build

1. Sign in to GitHub and open the pull request's **Checks** tab.
2. Select **Sanity** for the commit you want to test and open the run summary.
3. Under **Artifacts**, choose the build for your platform.

## Open the macOS app

The universal Xcode job builds for both Apple silicon and Intel.

1. Download the archive whose name starts with
   `binaries-macos-xcodebuild-universal-`.
2. In Finder, expand the downloaded archive, then expand
   `Retransmission.app.zip` inside it. The inner archive preserves the
   symbolic links in the app bundle.

If the job was skipped, failed or its artifact expired, you can
[build the pull request from source with Xcode](Building-Transmission.md#on-macos).

Only run builds from code you trust. Use a separate macOS test account
to keep the build away from your usual settings and torrents.
Open the extracted app from Finder and reproduce the steps in the pull request.
If macOS blocks the downloaded app, use the local Xcode build instructions above.

Report the commit, macOS version, Mac chip, steps and observed result on
the pull request. For a suspected regression, repeat the same steps on
the base revision and describe where the results differ.
