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
