#!/bin/sh
set -eu
if test "$#" = 0; then set -- xunsearch2; fi
case $1 in -*) set -- xunsearch2 "$@" ;; esac
if test "$1" = xunsearch2 || test "$1" = /opt/xunsearch2/bin/xunsearch2; then
    # Introspection and explicit config paths keep native CLI behavior.
    for arg do
        case $arg in -h|--help|--version|-c|--config|-c=*|--config=*) exec "$@" ;; esac
    done
    config=/data/xunsearch2.conf
    if test ! -e "$config" && test ! -L "$config"; then
        if test ! -w /data; then
            echo 'Cannot initialize /data/xunsearch2.conf: /data is not writable; use a writable volume or matching --user UID:GID.' >&2
            exit 1
        fi
        umask 077
        temporary=$(mktemp /data/.xunsearch2.conf.XXXXXX)
        trap 'rm -f "$temporary"' 0
        trap 'exit 1' 1 2 15
        cat /opt/xunsearch2/share/xunsearch2/container.conf > "$temporary"
        chmod 600 "$temporary"
        # A hard link publishes the complete file without overwriting a racing initializer.
        if ! ln "$temporary" "$config"; then
            test -e "$config" || test -L "$config" || exit 1
        fi
        rm -f "$temporary"
        trap - 0 1 2 15
    fi
    shift
    set -- xunsearch2 --config "$config" "$@"
fi
# The native master is PID 1 and receives docker stop's SIGTERM directly.
exec "$@"
