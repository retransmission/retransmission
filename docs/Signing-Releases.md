# Signing releases

A signature tells users that a download comes from us and hasn't been changed. Without one, Windows warns them about it.

## Windows

[SignPath Foundation](https://signpath.org/) signs our Windows installers for free. It keeps the private key, so we have no key to protect. Windows shows "SignPath Foundation" as the publisher.

### Sign a release

1. On GitHub, open **Actions > Sign Windows > Run workflow**. Choose `main` or a release branch, and `release-signing`.
2. Approve two requests in [SignPath](https://app.signpath.io/). First come our programs and the uninstaller, then the installers made from them. Each request waits up to five hours. Before you approve it, check that its branch and commit are the ones you want to release.
3. Download `signed-installers` from the finished run. The workflow doesn't publish them.

To try a change to the workflow, choose `test-signing` instead. It needs no approval, but Windows doesn't trust its certificate.

### Set it up from scratch

1. **Apply** at [signpath.org](https://signpath.org/), and read [their terms](https://signpath.org/terms). They ask for two-factor sign-in on GitHub and SignPath for the whole team, and for a "Code signing policy" on our website.
2. **Check the project** that SignPath creates for us:
   - Its slug is `retransmission`, and its repository URL is this repository's.
   - The trusted build system `GitHub.com` is linked to it.
   - It has the signing policies `test-signing` and `release-signing`, and the user "CI builds" is a submitter of both.
   - `release-signing` requires an approval, a trusted build system, and origin verification. At least two people are approvers.
   - `release-signing` allows only the branches `main` and `*.*.x`, and only the build definition `.github/workflows/sign-windows.yml`.
3. **Add two artifact configurations** of the type "Custom", with the slugs `programs` and `installers`. Paste them from [`.signpath`](../.signpath). SignPath doesn't read those files, so paste them again after every change.
4. **Create a GitHub environment** named `signpath` that allows only the branches `main` and `*.*.x`.
5. **Create the token.** In SignPath, open **Users and Groups > CI builds** and choose **Regenerate token**. The old token stops working. Save the new one in the GitHub environment as the secret `SIGNPATH_API_TOKEN`.
6. **Update the organization ID** in [`sign-windows.yml`](../.github/workflows/sign-windows.yml) if SignPath gave us a new one.
7. **Run the workflow** with `test-signing`.
8. **Ask SignPath for the release certificate**, with a link to that run. Until they install it, the certificate is "CSR pending" and `release-signing` is "Invalid". There is nothing for us to upload.

### If it fails

- **SignPath rejects the files:** its copy of a configuration may be older than ours. Otherwise, a file is missing or has an unexpected product name or version. The request's page in SignPath says which.
- **`package` stops and asks for a signed uninstaller:** it got a different version of Inno Setup than `build` did. Start a new run.

## macOS

### Sign a release

1. Open **Actions > Sign macOS > Run workflow** and choose `main` or a release branch.
2. Check the commit and branch before approving the `macos-signing` deployment.
3. Download the `signed-macos` artifact. Publish the enclosed files for Apple silicon and Intel Macs.
   - `Retransmission-macos-universal.dmg` opens a Finder window where users can drag Retransmission into Applications.
   - `Retransmission-macos-universal.zip` contains the stapled app.

The workflow signs the Release app and disk image with Developer ID.
Apple notarizes both in one submission. The workflow staples each ticket and verifies both downloads before uploading them.
Publishing is manual. Nightly builds offer the same DMG and ZIP formats without Developer ID signing or notarization.

### Retry a notarization check

The `submit` job records Apple's submission ID in the run summary.
The `check` job waits up to five minutes. If it reports `In Progress`, Apple is still processing the image.

Choose **Re-run failed jobs** later in the same run. This checks the same submission and finishes packaging once Apple accepts it.
The workflow keeps the signed disk image for 30 days. Only publish the files in `signed-macos`.
**Re-run all jobs** creates a new submission.

If Apple rejects the image, read the notary log in `check` and fix the reported issues before starting a new run.

### Set it up from scratch

Restrict both GitHub environments to protected `main` and release branches (`*.*.x`).

Require a maintainer's approval for `macos-signing` and add these secrets.

| Secret | Value |
| --- | --- |
| `MACOS_CERTIFICATE_P12` | Base64 of a password-protected PKCS#12 export containing one Developer ID Application certificate and its private key |
| `MACOS_CERTIFICATE_PASSWORD` | Password for the export |

Store the API credentials in `macos-notarization`. Leave required reviewers off for this environment so submission and retries proceed automatically.

| Secret | Value |
| --- | --- |
| `APPLE_API_KEY_P8` | Full text of the App Store Connect team API private key, including the header, footer and line breaks |
| `APPLE_API_KEY_ID` | Key ID for that team key |
| `APPLE_API_ISSUER_ID` | Issuer ID from App Store Connect |

Use the same Apple Developer team for the certificate and the API key.

## Sparkle updates for macOS

**Prepare Sparkle update** creates a `sparkle-update` Actions artifact. It does not publish to the update server.
[Issue #1207](https://github.com/retransmission/retransmission/issues/1207) tracks hosting and deployment.

### One-time setup

1. Generate a Retransmission key pair with Sparkle's [generate_keys](https://sparkle-project.org/documentation/). Back up the private key securely. Ship the public key in `SUPublicEDKey` before the first release.
2. Restrict the `sparkle` environment to `main` and require maintainer approval. Set the `APPLE_TEAM_ID` variable to the ten-character Developer ID team identifier. Set the `SPARKLE_PRIVATE_KEY` secret to the text exported by `generate_keys -x`.
3. Keep each release's final `Retransmission-macos-universal.zip` available at its original GitHub release URL. Sparkle verifies the exact bytes of that archive.

### Prepare an update

1. Publish the release on GitHub with its stapled ZIP and Markdown release notes. The tag must match the app version, optionally prefixed with `v`. Mark beta tags such as `4.3.0-beta.1` as prereleases. Nightly and development builds are excluded.
2. Run **Actions > Prepare Sparkle update** from `main` with that tag. For `previous`, enter one of the following.
   - `initial` starts an empty history. Use it only for the first feed.
   - A workflow run ID loads that run's signed feed. Choose the last feed you distributed, or the previous test run when rehearsing an upgrade. Actions artifacts expire.
   - `live` loads the signed feed from `https://update.retransmission.org/appcast.xml` once hosting is available.
3. Leave `deltas` enabled to let Sparkle generate patches from up to three earlier releases. Stable releases use stable bases. Beta releases can also use earlier betas. Disable it for a full ZIP update if old archives are unavailable.
4. Check the release and previous feed before approving the run. Download `sparkle-update` and inspect the new entry in `appcast.xml`.

The artifact contains the signed feed and only the new patches. Keep older patches referenced by the feed.
When hosting is ready, serve the new `.delta` files at the root of `https://update.retransmission.org/` before replacing `appcast.xml`.
Verify the downloads first. Preserve the signed XML byte for byte.
