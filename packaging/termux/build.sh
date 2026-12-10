TERMUX_PKG_HOMEPAGE=https://github.com/ahmedgbx7-droid/dibs
TERMUX_PKG_DESCRIPTION="Lightweight MCP server that lets AI agents control Termux/Android and Linux"
TERMUX_PKG_LICENSE="GPL-3.0"
TERMUX_PKG_LICENSE_FILE="LICENSE, third_party/httplib/LICENSE"
TERMUX_PKG_MAINTAINER="@ahmedgbx7-droid"
TERMUX_PKG_VERSION="1.3.5"
TERMUX_PKG_SRCURL=https://github.com/ahmedgbx7-droid/dibs/archive/refs/tags/v${TERMUX_PKG_VERSION}.tar.gz
TERMUX_PKG_SHA256=33c6ebcc5e551756233cbb59636d5b5030a6a423b8fc3865494883c349aa95ea
TERMUX_PKG_AUTO_UPDATE=true
# clang is needed at run time: Dibs compiles the extensions you drop into ~/.dibs/extensions.
TERMUX_PKG_DEPENDS="libbrotli, libc++, openssl, clang, zlib"
TERMUX_PKG_RECOMMENDS="termux-api"
TERMUX_PKG_SUGGESTS="gdb"
TERMUX_PKG_BUILD_DEPENDS="nlohmann-json"
