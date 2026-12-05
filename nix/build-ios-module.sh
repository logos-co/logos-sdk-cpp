# The body of the app mkLogosCppModule gives for an iOS target (nix/mobile-module.nix sets src, target,
# sdk, platform, clangTarget, bundlePlatform, minIos, libName, version, exportsFile, sdkcpp, auditArgs
# and cmakeArgs, and defines logosPreConfigure). Needs Xcode, which Nix does not pin (D31, I47): the
# module is built when the app runs. It builds the module through the SDK's CMake package and ships it as
# a framework, `<libName>.framework/<libName>`, install name `@rpath/<libName>.framework/<libName>`
# [G106 (a): an app embeds each module as a framework]. Its only signature is an ad-hoc one: the app that
# embeds the framework signs it.
#
# Usage: <app> [DIR]   writes DIR/<libName>.framework, DIR/build.log and DIR/audit.txt (default
#                      build/ios/<target>). A module that fails the build or the audit is not written.

mkdir -p "${1:-build/ios/$target}"
out=$(cd "${1:-build/ios/$target}" && pwd)
framework=$libName.framework
# What an earlier run left must not stand beside this run's log.
rm -rf "${out:?}/$framework" "$out/build.log" "$out/audit.txt"

# A Nix shell's DEVELOPER_DIR, SDKROOT and deployment target name Nix's macOS SDK, where no iOS SDK is;
# and its `xcrun` may be xcbuild's. Xcode's, from any caller's environment.
unset DEVELOPER_DIR SDKROOT MACOSX_DEPLOYMENT_TARGET IPHONEOS_DEPLOYMENT_TARGET
xcrun=/usr/bin/xcrun
if ! clang=$("$xcrun" --sdk "$sdk" -f clang 2>/dev/null) ||
  ! sysroot=$("$xcrun" --sdk "$sdk" --show-sdk-path 2>/dev/null); then
  echo "build-ios: no $sdk SDK; install Xcode and select it with xcode-select" >&2
  exit 1
fi
toolchain=$(dirname "$clang")

work=$(mktemp -d "${TMPDIR:-/tmp}/lcn-ios-cpp-XXXXXX")
trap 'rm -rf "$work"' EXIT

# The module's own native dependencies, for this target (nix/mobile-module.nix, depsDoc).
export LOGOS_TARGET=$target LOGOS_AUTOCONF_HOST=aarch64-apple-darwin
export LOGOS_CC=$toolchain/clang LOGOS_CXX=$toolchain/clang++
LOGOS_AR=$("$xcrun" --sdk "$sdk" -f ar)
LOGOS_RANLIB=$("$xcrun" --sdk "$sdk" -f ranlib)
export LOGOS_AR LOGOS_RANLIB
export LOGOS_TARGET_CFLAGS="-target $clangTarget -isysroot $sysroot -fPIC"
export LOGOS_DEPS_PREFIX=$work/deps
mkdir -p "$LOGOS_DEPS_PREFIX"
cmakeFlagsArray=()
(
  cd "$work"
  logosPreConfigure
  # The arguments it adds reach the configure step below through this file.
  : >"$work/cmake-flags"
  if [ "${#cmakeFlagsArray[@]}" -gt 0 ]; then
    printf '%s\0' "${cmakeFlagsArray[@]}" >"$work/cmake-flags"
  fi
) >>"$out/build.log" 2>&1 </dev/null || {
  cat "$out/build.log" >&2
  echo "build-ios: preConfigure failed for $target, so $framework is not built" >&2
  exit 1
}
while IFS= read -r -d '' flag; do cmakeFlagsArray+=("$flag"); done <"$work/cmake-flags"

# CMake's own iOS support with Xcode's clang: the SDK's path decides the device or the simulator.
tree=$work/build
cmake -S "$src" -B "$tree" -G "Unix Makefiles" \
  -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT="$sysroot" \
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET="$minIos" \
  -DCMAKE_C_COMPILER="$toolchain/clang" -DCMAKE_CXX_COMPILER="$toolchain/clang++" \
  -DCMAKE_BUILD_TYPE=Release \
  -DLogosSdk_DIR="$sdkcpp/lib/cmake/LogosSdk" \
  -DLOGOS_PLACEMENT=direct -DLOGOS_SHARED_RUNTIME=OFF \
  "${cmakeArgs[@]}" "${cmakeFlagsArray[@]}" >>"$out/build.log" 2>&1 </dev/null ||
  { cat "$out/build.log" >&2; exit 1; }
cmake --build "$tree" --verbose >>"$out/build.log" 2>&1 </dev/null ||
  { cat "$out/build.log" >&2; exit 1; }
dylib=$(find "$tree" -name "lib$libName.dylib" -type f | head -1)
[ -n "$dylib" ] || { echo "build-ios: no lib$libName.dylib in the build" >&2; exit 1; }

# The framework: the library as its executable, under the install name an embedding app's run path
# finds (`@rpath/`, G910's audit), and its Info.plist. The install name is set after the link, which
# leaves the linker's ad-hoc signature stale, so the bundle is signed again, ad hoc, and verified.
fw=$work/$framework
mkdir -p "$fw"
cp "$dylib" "$fw/$libName"
chmod u+w "$fw/$libName"
"$("$xcrun" -f install_name_tool)" -id "@rpath/$framework/$libName" "$fw/$libName" \
  >>"$out/build.log" 2>&1 || { cat "$out/build.log" >&2; exit 1; }
# A bundle identifier has no `_` [IMPL: co.logos.module.<libName>].
bundleId=co.logos.module.$(printf '%s' "$libName" | tr '_' '-')
cat >"$fw/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleExecutable</key><string>$libName</string>
  <key>CFBundleIdentifier</key><string>$bundleId</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>$libName</string>
  <key>CFBundlePackageType</key><string>FMWK</string>
  <key>CFBundleShortVersionString</key><string>$version</string>
  <key>CFBundleSupportedPlatforms</key><array><string>$bundlePlatform</string></array>
  <key>CFBundleVersion</key><string>$version</string>
  <key>MinimumOSVersion</key><string>$minIos</string>
</dict>
</plist>
EOF
{
  /usr/bin/plutil -lint "$fw/Info.plist" &&
    /usr/bin/codesign --force --sign - "$fw" &&
    /usr/bin/codesign --verify --strict --verbose "$fw"
} >>"$out/build.log" 2>&1 || { cat "$out/build.log" >&2; exit 1; }

# Audited where it was built; only a framework that passes reaches DIR. The audit reads an ld64 list by
# the name `.exports` (the C++ SDK names it `.exp`), and prints its faults on standard error, so both
# streams go to audit.txt, with the library named by its path in DIR.
cp "$exportsFile" "$work/$libName.exports"
if ! mobile-audit --platform "$platform" "${auditArgs[@]}" --exports "$work/$libName.exports" \
  "$fw/$libName" 2>&1 | sed "s|^$fw/|$out/$framework/|" | tee "$out/audit.txt"; then
  echo "build-ios: mobile-audit refused $framework/$libName, so it is not written to $out" >&2
  exit 1
fi
cp -R "$fw" "$out/"
