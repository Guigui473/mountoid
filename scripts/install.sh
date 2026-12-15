#!/usr/bin/env bash
# Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
#
# One-shot install from source: dependencies, build, copy to /Applications,
# launch. Building locally avoids Gatekeeper's "unidentified developer"
# warning of downloaded, non-notarised apps.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)

command -v brew >/dev/null || {
    echo "Homebrew est requis : https://brew.sh" >&2
    exit 1
}
xcode-select -p >/dev/null 2>&1 || xcode-select --install

echo "==> Dépendances (libusb, pkg-config, macFUSE)"
brew list libusb >/dev/null 2>&1 || brew install libusb
brew list pkg-config >/dev/null 2>&1 || brew list pkgconf >/dev/null 2>&1 || brew install pkg-config
if [ ! -d /Library/Filesystems/macfuse.fs ]; then
    echo "    macFUSE va être installé (mot de passe administrateur demandé)."
    brew install --cask macfuse
fi
# macFUSE FSKit extension: register it with LaunchServices only if macOS
# does not list it. Re-registering an extension that is already registered
# makes FSKit refuse every mount until the Mac restarts (macFUSE then asks
# to "register the file system extension"). Runs as the user, never sudo.
MFAPP=/Library/Filesystems/macfuse.fs/Contents/Resources/macfuse.app
LSREG=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister
MFEXT=$(pluginkit -m -p com.apple.fskit.fsmodule 2>/dev/null || true)
case "$MFEXT" in
    *io.macfuse.app.fsmodule.macfuse*) ;;
    *)  if [ -d "$MFAPP" ]; then
            echo "==> Enregistrement de l'extension macFUSE"
            "$LSREG" -f "$MFAPP" || true
        fi ;;
esac

"$ROOT/scripts/build-app.sh"

echo "==> Installation dans /Applications"
pkill -x Mountoid 2>/dev/null || true
# Old helpers unmount and finish their uploads on SIGTERM.
pkill -TERM -x mountoid-fs 2>/dev/null || true
# Wait for both to exit, or LaunchServices fails with -600.
for _ in $(seq 1 40); do
    pgrep -x Mountoid >/dev/null || pgrep -x mountoid-fs >/dev/null || break
    sleep 0.25
done
rm -rf /Applications/Mountoid.app
cp -R "$ROOT/dist/Mountoid.app" /Applications/
open /Applications/Mountoid.app || { sleep 2; open /Applications/Mountoid.app; }

cat <<'EOF'

Mountoid est lancé (icône de téléphone dans la barre des menus).

Dernière étape, une seule fois :
  Réglages Système → Général → Ouverture et extensions →
  Extensions du système de fichiers → activer « macFUSE ».

Côté téléphone (recommandé) :
  Options pour les développeurs → Configuration USB par défaut →
  Transfert de fichiers.
EOF
