#!/bin/zsh
# Build, install and activate a new Magpie dext, then end the running old one.
#
# macOS won't terminate a dext that is in use when it is replaced ("Failed to
# terminate dext ..., it is being replaced"); the old process would keep the
# IOUserResources match until the next reboot. Killing it makes the kernel tear
# down its controller and match the new version. Needs sudo for that step.
set -euo pipefail
cd "${0:A:h}/.."

# CFBundleVersion must increase for an upgrade and be a valid kext version
# (at most 4 digits), so count builds in an ignored file.
counter=.reload-version
version=$(( $(cat $counter 2>/dev/null || echo 3) + 1 ))
echo $version > $counter
xcodegen generate --quiet
xcodebuild -project Magpie.xcodeproj -scheme Magpie -configuration Debug \
  -destination 'generic/platform=macOS' -derivedDataPath build -allowProvisioningUpdates \
  CURRENT_PROJECT_VERSION=$version \
  build -quiet

rm -rf /Applications/Magpie.app
cp -R build/Build/Products/Debug/Magpie.app /Applications/
/Applications/Magpie.app/Contents/MacOS/Magpie activate

old=$(pgrep -f 'at.wherethingsare.magpie.driver.dext/at.wherethingsare.magpie.driver' || true)
if [[ -n "$old" ]]; then
  echo "Ending old driver process(es): $old"
  sudo kill $old
fi
sleep 3
systemextensionsctl list | grep magpie || true
