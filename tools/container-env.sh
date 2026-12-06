#!/bin/sh
# Run development tools against the private toolchain, inside the container only.
set -eu

if [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ]; then
    echo 'Calendar development must run inside a container.' >&2
    exit 1
fi

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
prefix="$root/.superpowers/deps/prefix"
export PKG_CONFIG_PATH="$prefix/lib/pkgconfig:$prefix/share/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export LD_LIBRARY_PATH="$prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export GI_TYPELIB_PATH="$prefix/lib/girepository-1.0${GI_TYPELIB_PATH:+:$GI_TYPELIB_PATH}"
# The private libgirepository only searches its own prefix by default. The private
# prefix has no GLib typelibs (GLib is built without introspection), so keep the
# container's typelibs available afterwards for Blueprint and other PyGObject tools.
system_typelibs=$(PKG_CONFIG_PATH= /usr/bin/pkg-config --variable=typelibdir gobject-introspection-1.0 2>/dev/null || true)
if [ -n "$system_typelibs" ]; then
    export GI_TYPELIB_PATH="$GI_TYPELIB_PATH:$system_typelibs"
fi
export PYTHONPATH="$prefix/lib/python3/dist-packages${PYTHONPATH:+:$PYTHONPATH}"
export XDG_DATA_DIRS="$prefix/share:/usr/local/share:/usr/share"
# Private GLib still needs the container's TLS and proxy modules for libsoup.
system_gio_modules=$(PKG_CONFIG_PATH= /usr/bin/pkg-config --variable=giomoduledir gio-2.0)
export GIO_EXTRA_MODULES="$system_gio_modules${GIO_EXTRA_MODULES:+:$GIO_EXTRA_MODULES}"
export PATH="$prefix/bin:$PATH"
exec "$@"
