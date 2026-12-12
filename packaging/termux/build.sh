TERMUX_PKG_HOMEPAGE=https://github.com/ahmedgbx7-droid/dibs
TERMUX_PKG_DESCRIPTION="Lightweight MCP server that lets AI agents control Termux/Android and Linux"
TERMUX_PKG_LICENSE="GPL-3.0"
TERMUX_PKG_LICENSE_FILE="LICENSE, third_party/httplib/LICENSE"
TERMUX_PKG_MAINTAINER="@ahmedgbx7-droid"
TERMUX_PKG_VERSION="1.3.6"
TERMUX_PKG_SRCURL=https://github.com/ahmedgbx7-droid/dibs/archive/refs/tags/v${TERMUX_PKG_VERSION}.tar.gz
TERMUX_PKG_SHA256=2b59f46f2d0a67e377fc6aa4b986139cfbf45e8596fa16590b0cea6f90a52b93
TERMUX_PKG_AUTO_UPDATE=true
# clang is needed at run time: Dibs compiles the extensions you drop into ~/.dibs/extensions.
TERMUX_PKG_DEPENDS="libbrotli, libc++, openssl, clang, zlib"
TERMUX_PKG_RECOMMENDS="termux-api"
TERMUX_PKG_SUGGESTS="gdb"
TERMUX_PKG_BUILD_DEPENDS="nlohmann-json"
