# netglobe

A live network monitor written in C with SDL2: a neon wireframe globe
shows where your traffic goes. A HUD lists every remote IPv4/IPv6 endpoint
with RX/TX bytes and bytes per second.

* raw packet capture (`AF_PACKET`, all interfaces or `-i IFACE`), accounting per remote host
* offline geolocation with the bundled **DB-IP IP-to-City Lite** database (MMDB format,
  read by a small built-in reader, so no libmaxminddb is needed)
* glowing globe with Natural Earth continent outlines, pulse rings at remote locations,
  great-circle arcs from your home location, and particles that travel in the direction of the traffic
  (`#66ccff` = inbound, `#ffff66` = outbound, as xosview shows them)
* throughput readouts, a 2-minute bandwidth graph, a scrollable host table, reverse DNS,
  and a detail card for the selected host (distance, light-speed RTT, ports, packets, peak rate)

## Build

Needs Linux, a C compiler, `pkg-config`, and the development files of `SDL2`,
`libX11` (for `Xft.dpi` and the window class), `freetype2` and `fontconfig`. `configure` checks for all of them.

    ./autogen.sh      # only in a git checkout; release tarballs ship configure
    ./configure
    make update-db    # fetch the GeoIP database (not in git: it is ~120 MB)
    make
    make install      # binary + data under the prefix (default /usr/local)

The program looks for its data in `./data`, next to the binary, and in
`$prefix/share/netglobe`.

On Gentoo, an ebuild is in [haschka/gentoo-overlay](https://github.com/haschka/gentoo-overlay)
(`net-analyzer/netglobe`). It downloads the database and grants the capture
capability to members of the `pcap` group.

## Run

Per-host byte counts need raw packet capture: run as root, or give the binary the capability once:

    su -c 'make setcap'        # setcap cap_net_raw,cap_net_admin=eip ./netglobe
    ./netglobe

Without the capability it falls back to **proc mode**. Interface totals come from
`/proc/net/dev` and the endpoints from `/proc/net/{tcp,udp}{,6}`. Hosts and the globe still work, but there are
no per-host byte counts.

Options:

    -i, --iface IF      capture only on interface IF
    -p, --proc          force /proc mode
    -n, --no-dns        disable reverse DNS lookups
        --home LAT,LON  home location (default: geolocate your public interface address)
        --hires         1:50m coastlines instead of 1:110m land outlines
        --db FILE       alternative .mmdb (GeoLite2-City works too)
        --map FILE      alternative GeoJSON outlines
    -f, --fullscreen
        --screenshot F  save a BMP after 7 s and exit

## Interface

netglobe shares its interface with [nebu](https://github.com/haschka/nebu),
[pinsel](https://github.com/haschka/pinsel), [veda](https://github.com/haschka/veda) and
[xfiles](https://github.com/haschka/xfiles): black, white text, one accent colour `#66ccff`, and
DejaVu Sans Mono 8 at the resolution of `Xft.dpi`, with every length derived from the font's line
height. A top bar names the program and what it shows, and its rule turns white while another
window has the keyboard, as fvwm and emacs draw an inactive window. The bottom bar is the echo
area and the minibuffer. The keys are emacs's: Meta is Alt or Super, and `M-x` runs any command
by name. A key with Control or Meta is named by the character the keyboard layout types for it,
so `M->` is Alt+Shift+< on a German keyboard as well. The text is drawn from a glyph atlas with
ASCII, Latin-1 and Latin Extended-A (city names such as München, São Paulo or Kraków); any other
character shows as `?`.

| key | command |
|---|---|
| `C-n` `C-p`, `<down>` `<up>` | next-host, previous-host (selects it and turns the globe to it) |
| `C-v` `M-v`, `<next>` `<prior>` | a page of hosts down / up (the help, while it is open) |
| `M-<` `M->`, `<home>` `<end>` | first-host, last-host |
| `C-s` `C-r` | isearch-forward / -backward: find a host by address, name, city or country |
| `M-w` | kill-ring-save: copy the selected host's address |
| `C-l`, `RET` | recenter: turn the globe to the selected host, or home |
| `C-c r`, `r` | reset-view |
| `C-c a`, `a` | toggle-arcs |
| `C-c l`, `l` | toggle-lan |
| `C-c SPC`, `SPC` | toggle-spin |
| `+` `=` `C-c +`, `-` `C-c -` | zoom-in, zoom-out |
| `C-c f`, `<f11>`, `f` | toggle-fullscreen |
| `C-g`, `ESC` | keyboard-quit: leave a prefix or the minibuffer, close the help, deselect |
| `M-x` | execute-extended-command, with completion |
| `<f1>`, `C-h b`, `C-h ?` | help: every key and command |
| `C-h k`, `C-h f` | describe-key, describe-function |
| `C-x C-=` `C-x C--` `C-x C-0` | text-scale-increase, -decrease, -reset |
| `C-x C-c`, `q` | quit |

The mouse: drag to turn the globe (with inertia), the wheel to zoom (or to scroll the table and
the help when over them), click a marker or a table row to select it, right-click to deselect.

## Data

`data/` holds the downloaded datasets. Refresh them with `make update-db` (DB-IP publishes a new
version every month) and `make update-map`.

* IP geolocation: [IP Geolocation by DB-IP](https://db-ip.com), CC BY 4.0. The attribution is shown in the bottom bar.
* Map outlines: [Natural Earth](https://www.naturalearthdata.com), public domain.

## Notes

* Bytes are counted as the full captured frame length. TSO/GRO super-packets are counted at their real size.
* Loopback traffic is ignored. Traffic forwarded through local bridges (docker) can show up on
  both the bridge and the uplink. Use `-i` to restrict capture to one interface.
* Hosts idle for 15 minutes are pruned.
