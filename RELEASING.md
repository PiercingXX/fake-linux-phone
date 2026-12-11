# Releasing FakeLinux

The app checks `https://api.github.com/repos/PiercingXX/fake-linux-phone/releases/latest`
when it opens (at most every 6 hours) and offers the update in-app. A release
reaches users only if it follows these steps.

## One-time: release key

Every release must be signed with the same key, otherwise Android rejects the
in-app update. Create it once and keep it (and its passwords) safe; share it
privately with other maintainers. Never commit it.

```bash
mkdir -p ~/.fakelinux
keytool -genkeypair -v -keystore ~/.fakelinux/fakelinux-release.jks \
  -alias fakelinux -keyalg RSA -keysize 4096 -validity 10000
```

Then create `app/android/key.properties` (git-ignored):

```properties
storeFile=$HOME/.fakelinux/fakelinux-release.jks
storePassword=<store password>
keyAlias=fakelinux
keyPassword=<key password>
```

CI can use the environment variables `FAKELINUX_KEYSTORE`,
`FAKELINUX_KEYSTORE_PASSWORD`, `FAKELINUX_KEY_ALIAS` and `FAKELINUX_KEY_PASSWORD`
instead. Without a key the release build falls back to the debug key; such an
APK installs fine but cannot update a published release.

No release has been published yet. Sign the first one (v0.1.0) with the
release key, because a later key change forces every user to uninstall and
reinstall.

## Before the first public release

`COMPLIANCE.md` lists licensing items that are still open. Publishing an APK
distributes GPL binaries, so close those items (or decide how to handle them)
before the first public release.

## Each release

1. Bump `version:` in `app/pubspec.yaml`, both parts: `0.2.0+2` (name + build number).
   The build number must go up every release or Android refuses the update.
2. Check: CI is green on the commit you are releasing, or run locally:
   `tests/hook/run.sh`, then in `app/`: `flutter analyze` and `flutter test`.
3. Build from a clean checkout:
   ```bash
   scripts/fetch-bootstrap.sh
   cd app && flutter build apk --release
   ```
   The build compiles `libsocket_hook.so` with the NDK and CMake 3.22.1
   (`sdkmanager "cmake;3.22.1"` if Gradle cannot find it).
4. If the bootstrap changed, regenerate `docs/bootstrap-manifest.json` with
   `scripts/bootstrap-manifest.py` and update the hashes in `COMPLIANCE.md`.
5. Create a GitHub release on `PiercingXX/fake-linux-phone` with tag `v0.2.0` (must match the
   version name) and attach `app/build/app/outputs/flutter-apk/app-release.apk`.
   The first `.apk` asset is what the app downloads. Attach the source archive for the
   same tag beside it (see `COMPLIANCE.md`).
6. The release notes are shown in the in-app update sheet; keep them short.

Drafts and pre-releases are ignored by the update check.
