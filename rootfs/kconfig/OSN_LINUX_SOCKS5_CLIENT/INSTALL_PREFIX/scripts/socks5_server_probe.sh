#!/bin/sh
#
# Probe a SOCKS5 server: connect and run the method selection step of the
# handshake (RFC 1928, section 3) and, with credentials, the username/password
# authentication (RFC 1929). Like hev-socks5-tunnel, the probe offers the single
# method username/password when its configuration has credentials, "no
# authentication" otherwise. So a passing probe means the tunnel's own
# connections to this server would get past the authentication too.
#
# The server address, port and credentials are read from the hev-socks5-tunnel
# configuration file: the probe checks what the running tunnel uses, and the
# credentials appear on no command line and in no environment.
#
# Note: The probe connection done here has no socket fwmark set, unlike
# the tunnel's own connections when a mark is configured. With a default
# route into the tunnel, a server that is not on a directly connected subnet
# thus needs a policy routing rule for the probe to bypass the
# tunnel, for example:
#   ip rule add to HOST ipproto tcp dport PORT lookup main pref N
#
# Usage: socks5_server_probe.sh CONF_FILE
#
# Exit status:
#   0  server accepted the offered method and, if any, the credentials
#   1  server rejected them, is not a SOCKS5 server or is unreachable; reason on stdout
#   2  usage error, unusable CONF_FILE or a required tool is missing
#

PROBE_TIMEOUT=5  # whole probe; also bounds an unanswered connect

LC_ALL=C         # ${#var} counts bytes

CONF=$1

# Sanity checks: arguments, required tools, readable config file
[ -n "$CONF" ] || { echo "usage: $0 CONF_FILE"; exit 2; }
for tool in nc hexdump timeout sed mkfifo mktemp; do
    type $tool >/dev/null 2>&1 || { echo "$tool not found"; exit 2; }
done
[ -r "$CONF" ] || { echo "cannot read $CONF"; exit 2; }

# Older busybox timeout takes the seconds through -t
timeout=$(timeout -t 0 true 2>/dev/null && echo timeout -t || echo timeout)

# Value of a "  KEY: VALUE" line of the configuration, a single-quoted VALUE unquoted
conf_get()
{
    sed -n "/^  $1: /{s/^  $1: //;s/^'\(.*\)'\$/\1/;s/''/'/g;p;}" "$CONF"
}

HOST=$(conf_get address)
PORT=$(conf_get port)
user=$(conf_get username)
pass=$(conf_get password)
[ -n "$HOST" ] && [ -n "$PORT" ] || { echo "no server address or port in $CONF"; exit 2; }

# Method selection message: version 5, one method, the method byte.
# Octal escapes: \x is not understood by every printf.
if [ -n "$user" ] && [ -n "$pass" ]; then
    method=02; greeting='\005\001\002'
else
    method=00; greeting='\005\001\000'
fi

# Next N reply bytes from the server in hex, fewer if nc ends first.
# One byte per hexdump unit, so a short reply is not padded to look like a
# valid one, and -v, as a repeated unit would otherwise print as "*".
reply()
{
    hexdump -v -n $1 -e '/1 "%02x"' <&3
}

dir=$(mktemp -d) || exit 2

trap 'kill $nc_pid 2>/dev/null; rm -rf "$dir"' EXIT
trap 'exit 1' HUP INT TERM  # Cleanup through the EXIT trap, which a signal skips
trap '' PIPE                # A write after nc has ended fails instead of killing the probe

# nc runs in the background, connected to the script through two FIFOs:
# the script writes requests to "in", nc's stdin, and reads replies
# from "out", nc's stdout. So each reply is checked before anything more is sent.
# When the timeout ends nc, reads from "out" see EOF.
mkfifo "$dir/in" "$dir/out" || exit 2
$timeout $PROBE_TIMEOUT nc "$HOST" "$PORT" <"$dir/in" >"$dir/out" &
nc_pid=$!

# Opening a FIFO blocks until its other end is opened too, so the FIFOs are
# opened in the same order as nc opens them, "in" first.
exec 4>"$dir/in" 3<"$dir/out"

# Open FIFOs work without their names. Removing them now make sure we leave
# nothing behind even when the probe would be killed with SIGKILL, which no
# trap can catch.
rm -rf "$dir"

# Method selection reply: version 5 and the chosen method,
# ff if none of the offered methods is acceptable
printf "$greeting" >&4  # Send the greeting
r=$(reply 2)            # Expect 05 and the offered method, else exit without sending credentials
case "$r" in
    "05$method") [ $method = 02 ] || exit 0 ;;  # No authentication: done
    05ff)        echo "server rejected auth method $method"; exit 1 ;;
    "")          echo "no SOCKS5 reply within ${PROBE_TIMEOUT}s (unreachable, refused or not SOCKS5)"; exit 1 ;;
    *)           echo "unexpected reply $r to auth method $method"; exit 1 ;;
esac

# The server chose username/password: send the credentials.
#   - Username/password request: version 1, each field after its length byte.
#   - printf is a shell builtin, so the credentials appear in no process arguments.
printf "\\001\\$(printf %03o ${#user})%s\\$(printf %03o ${#pass})%s" "$user" "$pass" >&4

# Server reply: version 1 and the status, 00 for success
r=$(reply 2)
case "$r" in
    0100) exit 0 ;;
    01??) echo "server rejected the credentials" ;;
    "")   echo "no reply to the credentials within ${PROBE_TIMEOUT}s" ;;
    *)    echo "unexpected reply $r to the credentials" ;;
esac
exit 1
