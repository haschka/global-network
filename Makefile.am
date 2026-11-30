bin_PROGRAMS = netglobe
netglobe_SOURCES = \
	src/main.c \
	src/capture.c src/capture.h \
	src/mmdb.c src/mmdb.h \
	src/geo.c src/geo.h \
	src/render.c src/render.h \
	src/font.c src/font.h
netglobe_CPPFLAGS = -DNETGLOBE_DATADIR='"$(pkgdatadir)"'
netglobe_CFLAGS = -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation \
	$(DEPS_CFLAGS)
netglobe_LDADD = $(DEPS_LIBS)

# Natural Earth outlines (public domain) are small and ship with the source.
dist_pkgdata_DATA = data/land-110m.geojson data/coast-50m.geojson

# The DB-IP database (~120 MB) is too large for the git repository and is
# fetched with "make update-db". It is installed when present.
GEOIP_DB = data/dbip-city-lite.mmdb

install-data-local:
	@for f in $(GEOIP_DB); do \
	  if test -f "$$f"; then src="$$f"; \
	  elif test -f "$(srcdir)/$$f"; then src="$(srcdir)/$$f"; \
	  else echo "note: $$f not found, installing without GeoIP database (run 'make update-db')"; continue; fi; \
	  $(MKDIR_P) "$(DESTDIR)$(pkgdatadir)" && \
	  $(INSTALL_DATA) "$$src" "$(DESTDIR)$(pkgdatadir)/" || exit 1; \
	done

uninstall-local:
	rm -f "$(DESTDIR)$(pkgdatadir)/dbip-city-lite.mmdb"

dist_doc_DATA = README.md
EXTRA_DIST = autogen.sh LICENSE

DBIP_MONTH = `date +%Y-%m`

# Refresh the free DB-IP "IP to City Lite" database (monthly, CC BY 4.0)
update-db:
	$(MKDIR_P) data
	$(CURL) -fL -o data/dbip-city-lite.mmdb.gz \
		https://download.db-ip.com/free/dbip-city-lite-$(DBIP_MONTH).mmdb.gz
	gunzip -f data/dbip-city-lite.mmdb.gz

# Natural Earth outlines (public domain)
update-map:
	$(MKDIR_P) data
	$(CURL) -fL -o data/land-110m.geojson \
		https://raw.githubusercontent.com/nvkelso/natural-earth-vector/master/geojson/ne_110m_land.geojson
	$(CURL) -fL -o data/coast-50m.geojson \
		https://raw.githubusercontent.com/nvkelso/natural-earth-vector/master/geojson/ne_50m_coastline.geojson

# Grant the raw-socket capability so the monitor runs as a normal user (as root)
setcap: netglobe$(EXEEXT)
	$(SETCAP) cap_net_raw,cap_net_admin=eip ./netglobe$(EXEEXT)

.PHONY: update-db update-map setcap
