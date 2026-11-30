# NETGLOBE // live traffic monitor

A futuristic network monitor written in C with SDL2: a neon wireframe globe
shows where your traffic goes. A HUD lists every remote IPv4/IPv6 endpoint
with RX/TX bytes and bytes per second.

* raw packet capture (`AF_PACKET`, all interfaces or `-i IFACE`), accounting per remote host
* offline geolocation with the bundled **DB-IP IP-to-City Lite** database (MMDB format,
  read by a small built-in reader, so no libmaxminddb is needed)
* glowing globe with Natural Earth continent outlines, pulse rings at remote locations,
  great-circle arcs from your home location, and particles that travel in the direction of the traffic
  (mint = inbound, magenta = outbound)
* throughput readouts, a 2-minute bandwidth graph, a scrollable host table, reverse DNS,
  and a "target lock" detail card (distance, light-speed RTT, ports, packets, peak rate)

## Build

Needs Linux, a C compiler, `pkg-config`, and the development files of `SDL2`,
`freetype2` and `fontconfig`. `configure` checks for all of them.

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

Controls: drag to rotate (with inertia), wheel to zoom (scroll when over the table),
click a marker or table row to lock on, right-click/Esc to release, `Space` for auto-spin,
`A` for arcs, `L` to hide/show LAN hosts, `F`/`F11` for fullscreen, `R` to reset the view, `Q` to quit.

## Data

`data/` holds the downloaded datasets. Refresh them with `make update-db` (DB-IP publishes a new
version every month) and `make update-map`.

* IP geolocation: [IP Geolocation by DB-IP](https://db-ip.com), CC BY 4.0. The attribution is shown in the UI footer.
* Map outlines: [Natural Earth](https://www.naturalearthdata.com), public domain.

## Notes

* Bytes are counted as the full captured frame length. TSO/GRO super-packets are counted at their real size.
* Loopback traffic is ignored. Traffic forwarded through local bridges (docker) can show up on
  both the bridge and the uplink. Use `-i` to restrict capture to one interface.
* Hosts idle for 15 minutes are pruned.
