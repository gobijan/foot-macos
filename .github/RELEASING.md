# Releasing Shoe

A release is a GitHub release with the notarized, universal `Shoe.app`
(zipped) and the Sparkle appcast, plus the Homebrew cask in
[gobijan/homebrew-tap](https://github.com/gobijan/homebrew-tap). It's
made on a Mac, with `make publish`; the signing keys stay in its
keychain.

Versions are independent semver (`<major>.<minor>.<patch>`, e.g.
`1.0.0`), defined as `shoe_version` in `macos/meson.build`; the git tag
is `v<version>` (so it doesn't collide with upstream foot's bare tags).

## Once

1. **Developer ID:** a "Developer ID Application" certificate, with its
   private key, in the login keychain (`security find-identity -v -p
   codesigning`).
2. **Notarization:** credentials for `notarytool`, in the keychain. With
   an App Store Connect API key (Users and Access > Integrations >
   Team Keys, role Developer):

   ```sh
   xcrun notarytool store-credentials <profile> \
       --key AuthKey_<key id>.p8 --key-id <key id> --issuer <issuer id>
   ```

   The first `make publish` asks for `<profile>`, and remembers it.

3. **Sparkle:** the key that updates are signed with, also in the
   keychain:

   ```sh
   macos/dist.sh --fetch-sparkle
   build-release/sparkle-*/bin/generate_keys --account foot-macos
   ```

   It prints the public key; it goes in `macos/dist.sh`
   (`SPARKLE_PUBLIC_KEY`). Back the private key up, e.g. in a password
   manager:

   ```sh
   build-release/sparkle-*/bin/generate_keys --account foot-macos -x sparkle-private-key
   ```

   Without it, no update can be signed: `Shoe.app` only installs updates
   signed with the key it was released with.

## Every release

```sh
make publish
```

It asks for everything, and publishes nothing before the last question.
`macos/publish.sh`:

1. checks what a release needs: everything committed and pushed (it
   offers to push), CI passed on this commit (it offers to wait for
   it), the Developer ID certificate, the notarization profile (asked
   for the first time, then remembered in the clone's git config,
   `foot.notaryprofile`) and
   Sparkle's key,
2. suggests the version from `shoe_version` in `macos/meson.build`
   (bump `shoe_version` there before releasing),
3. shows the release notes, the subjects of the commits since the
   previous release, and offers to edit them (`$VISUAL`, `$EDITOR`);
   write them for the users, Sparkle's update window shows them (see
   below),
4. asks whether to publish, then tags `HEAD`,
5. builds the universal `Shoe.app` with Sparkle, signs it with the
   hardened runtime, notarizes and staples it, and zips it
   (`macos/dist.sh`, also `make dist` for a build without releasing);
   it's optimized with a profile (`macos/pgo.sh`): windows open for a
   few seconds, and the Intel build needs Rosetta,
6. signs the zip for Sparkle, and writes the appcast,
7. pushes the tag, and creates the GitHub release with both,
8. updates the `shoe` cask in gobijan/homebrew-tap (the first release
   creates that repository).

### Release notes

People read them in the update window, in a few seconds. So:

- Short, simple sentences. One point for one change, one or two
  sentences each.
- What changes for the reader, in their words: what they see, type or
  no longer have to do. Not how it works inside, and not why it was
  wrong.
- Only what someone notices. A handful of points; small fixes share
  one ("Fixed: …").
- Where something is no longer done (kept, sent, asked), say in the
  same point what stays as it was. Otherwise it reads as if more was
  taken away.

If it fails, fix the cause and run `make publish` again: the tag is
only pushed once `Shoe.app` is built and notarized, and the edited
release notes are kept (`build-release/release-notes-<version>.md`).

Installed copies find the update through the appcast of the latest
release
(`https://github.com/gobijan/shoe/releases/latest/download/appcast.xml`);
Homebrew users get it with `brew upgrade` too.
