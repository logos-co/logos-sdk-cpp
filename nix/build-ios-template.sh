# The body of `nix run .#build-ios-template` (nix/mobile.nix sets template, generated, sdkcpp and refuse).
# Needs Xcode. Builds the template module through the SDK's CMake package for arm64 iOS devices and for
# the arm64 iOS simulator, iOS 15.0 (DECISIONS I47), with exceptions on and off, and audits each library.
# None carries a signature of its own beyond what the linker adds: the app that embeds one signs it.
#
# Usage: build-ios-template [DIR]   writes DIR/<sdk>-<exceptions>/libgreeter_module.dylib, with its
#                                   build.log and audit.txt, for iphoneos and iphonesimulator, exceptions
#                                   on and off (default build/ios-template). A library the audit refuses
#                                   is not written; its build.log and audit.txt are.

minIos=15.0 # [IMPL] the oldest iOS the binaries target, as logos-sdk-common's test-ios and core's frameworks

mkdir -p "${1:-build/ios-template}"
out=$(cd "${1:-build/ios-template}" && pwd)

# Xcode's tools only, the Xcode that xcode-select names; DEVELOPER_DIR is not read. A Nix shell on macOS
# points DEVELOPER_DIR and SDKROOT at Nix's macOS SDK and may put xcbuild's xcrun first in PATH, which knows
# no iOS SDK: the system's xcrun.
unset DEVELOPER_DIR SDKROOT MACOSX_DEPLOYMENT_TARGET
xcrun=/usr/bin/xcrun
if ! clang=$("$xcrun" --sdk iphoneos -f clang 2>/dev/null) ||
  ! "$xcrun" --sdk iphonesimulator --show-sdk-path >/dev/null 2>&1; then
  echo "build-ios-template: no iOS SDK; install Xcode and select it with xcode-select" >&2
  exit 1
fi
toolchain=$(dirname "$clang")
export PATH="$toolchain:$PATH"

work=$(mktemp -d "${TMPDIR:-/tmp}/lcn-ios-template-XXXXXX")
trap 'rm -rf "$work"' EXIT

# The ld64 list the library is linked with, under the name the audit reads (.exports); the C++ SDK
# names it .exp.
cp "$generated/greeter_module.exp" "$work/greeter_module.exports"

build() { # build SDK PLATFORM EXCEPTIONS
  local sysroot dir=$out/$1-$3 tree=$work/$1-$3
  sysroot=$("$xcrun" --sdk "$1" --show-sdk-path)
  rm -rf "$dir"
  mkdir -p "$dir"
  local noexc=OFF
  [ "$3" = noexc ] && noexc=ON
  cmake -S "$template" -B "$tree" -G "Unix Makefiles" \
    -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT="$sysroot" \
    -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET="$minIos" \
    -DCMAKE_CXX_COMPILER="$toolchain/clang++" \
    -DCMAKE_BUILD_TYPE=Release \
    -DLogosSdk_DIR="$sdkcpp/lib/cmake/LogosSdk" \
    -DLOGOS_GENERATED_DIR="$generated" \
    -DLOGOS_NO_EXCEPTIONS="$noexc" >"$dir/build.log" 2>&1 </dev/null ||
    { cat "$dir/build.log" >&2; return 1; }
  cmake --build "$tree" --verbose >>"$dir/build.log" 2>&1 </dev/null ||
    { cat "$dir/build.log" >&2; return 1; }
  # Audited where it was built; only a library that passes reaches DIR. The audit prints its faults on
  # standard error, so both streams go to audit.txt, with the library named by its path in DIR.
  if ! mobile-audit --platform "$2" "${refuse[@]}" --exports "$work/greeter_module.exports" \
    "$tree/libgreeter_module.dylib" 2>&1 |
    sed "s|^$tree/libgreeter_module.dylib:|$dir/libgreeter_module.dylib:|" | tee "$dir/audit.txt"; then
    echo "build-ios-template: mobile-audit refused $1-$3/libgreeter_module.dylib, so it is not written" >&2
    return 1
  fi
  install -m644 "$tree/libgreeter_module.dylib" "$dir/"
}

status=0
for exceptions in exc noexc; do
  build iphoneos ios "$exceptions" || status=1
  build iphonesimulator ios-simulator "$exceptions" || status=1
done
exit "$status"
