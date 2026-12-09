# source this (from bash) before building XNU on Linux
# Everything is found relative to this file. THEOS (default ~/theos) provides the cctools and the
# Darwin SDK; XNU_SRC is the kernel tree (xnu/apply.sh creates it).
DARWIN_REDWOOD=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
export DARWIN_REDWOOD
export XNU_HOST_OS=$(uname)
# On macOS there is no theos: xnu-deps/setup.sh lays out xnu-deps/theos-mac like one (links to the
# cctools of Xcode and to the iPhoneOS 16.5 SDK of github.com/theos/sdks).
if [ "$XNU_HOST_OS" = Darwin ]; then
	export THEOS=${THEOS:-$DARWIN_REDWOOD/xnu-deps/theos-mac}
else
	export THEOS=${THEOS:-$HOME/theos}
fi
# the kernel tree and SDK are the OS profile's (profiles/*.conf; ios-16.5 unless OS_PROFILE or .os-profile says otherwise)
_scion_profile() { (cd "$DARWIN_REDWOOD" && OS_PROFILE_QUIET=1 python3 tools/os-profile.py get "$1" 2>/dev/null) || echo "$2"; }
export XNU_SRC=${XNU_SRC:-$DARWIN_REDWOOD/xnu-src/xnu-8796.141.3}
export XNUDEPS=$DARWIN_REDWOOD/xnu-deps
export PATH=$XNUDEPS/host/bin:$PATH
export XNU_ARCH_STRING=${XNU_ARCH_STRING:-arm64}
export XNU_SDK_VERSION=${XNU_SDK_VERSION:-16.5}
export XNU_SDK_PATH=${XNU_SDK_PATH:-$XNUDEPS/sdk/iPhoneOS$XNU_SDK_VERSION.xnu.sdk}
export XNU_PLATFORM_PATH=$XNUDEPS/sdk/Platforms/iPhoneOS.platform
export FAKEROOT_DIR=$XNU_SDK_PATH
