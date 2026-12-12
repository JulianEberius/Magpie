#!/bin/zsh
# Build a Developer ID signed, notarized Magpie.app and zip it.
#
# Signing and notarization go through the Apple account Xcode is signed in to
# (automatic signing; no notarytool credentials needed). The result is
# build/release/Magpie-<version>.zip.
#
# To build with an Xcode other than the selected one, set DEVELOPER_DIR.
set -euo pipefail
cd "${0:A:h}/.."

out=build/release
# The driver's CFBundleVersion must increase for an upgrade, so releases
# share the build counter with Scripts/reload.sh.
counter=.reload-version
build=$(( $(cat $counter 2>/dev/null || echo 3) + 1 ))
echo $build > $counter

rm -rf $out
xcodegen generate --quiet
xcodebuild -project Magpie.xcodeproj -scheme Magpie -configuration Release \
  -destination 'generic/platform=macOS' -derivedDataPath build \
  -archivePath $out/Magpie.xcarchive -allowProvisioningUpdates \
  CURRENT_PROJECT_VERSION=$build \
  archive -quiet

# Re-signs with Developer ID and uploads to the notary service.
xcodebuild -exportArchive -archivePath $out/Magpie.xcarchive \
  -exportOptionsPlist Scripts/ExportOptions.plist -exportPath $out/export \
  -allowProvisioningUpdates > $out/export.log 2>&1 || { tail -20 $out/export.log; exit 1 }

echo "Uploaded, waiting for the notary service…"
tries=0
until xcodebuild -exportNotarizedApp -archivePath $out/Magpie.xcarchive \
    -exportPath $out/notarized > $out/notarize.log 2>&1; do
  tries=$(( tries + 1 ))
  if (( tries > 80 )); then
    tail -20 $out/notarize.log
    echo "No notarized app after 20 minutes" >&2
    exit 1
  fi
  sleep 15
done

app=$out/notarized/Magpie.app
xcrun stapler validate $app
spctl --assess --type execute --verbose $app
version=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' $app/Contents/Info.plist)
zip=$out/Magpie-$version.zip
ditto -c -k --keepParent $app $zip
echo "Release: $zip (version $version, build $build)"
