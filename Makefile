# Builds a self-contained minipkg binary. Run on Fedora, next to minipkg.py.
PREFIX ?= /usr/local
CA := $(firstword $(wildcard /etc/pki/tls/certs/ca-bundle.crt /etc/ssl/certs/ca-certificates.crt))
BIN := dist/minipkg
STATIC := dist/minipkg-static
RPMTOOLS := build/static/rpm build/static/rpmkeys build/static/rpmdb

.PHONY: all static install clean

all: $(BIN)

static: $(STATIC)

venv/bin/pyinstaller:
	python3 -m venv --system-site-packages venv
	venv/bin/pip install --ignore-installed pyinstaller staticx

# the rpm tools run as separate processes, so each needs its own libraries
build/static/%: venv/bin/pyinstaller
	mkdir -p build/static
	venv/bin/staticx "$$(command -v $*)" $@

# needs patchelf; carries glibc along, so the target needs no matching libc
$(STATIC): minipkg.py $(RPMTOOLS)
	mkdir -p build/certs
	cp -L $(CA) build/certs/ca.crt
	venv/bin/pyinstaller --onefile --noconfirm --name minipkg-dyn \
	  $(foreach t,$(RPMTOOLS),--add-binary "$(CURDIR)/$(t):bin") \
	  --add-data "$$(rpm --eval '%{_rpmconfigdir}'):rpm" \
	  --add-data "$(CURDIR)/build/certs/ca.crt:certs" \
	  minipkg.py
	venv/bin/staticx dist/minipkg-dyn $@

$(BIN): minipkg.py venv/bin/pyinstaller
	mkdir -p build/certs
	cp -L $(CA) build/certs/ca.crt
	venv/bin/pyinstaller --onefile --noconfirm \
	  --add-binary "$$(command -v rpm):bin" \
	  --add-binary "$$(command -v rpmkeys):bin" \
	  --add-binary "$$(command -v rpmdb):bin" \
	  --add-data "$$(rpm --eval '%{_rpmconfigdir}'):rpm" \
	  --add-data "$(CURDIR)/build/certs/ca.crt:certs" \
	  minipkg.py

# does not rebuild, so it is safe to run with sudo
install:
	test -x $(STATIC) -o -x $(BIN) || { echo "run 'make' or 'make static' first"; exit 1; }
	install -Dm755 $$(test -x $(STATIC) && echo $(STATIC) || echo $(BIN)) $(DESTDIR)$(PREFIX)/bin/minipkg

clean:
	rm -rf build dist venv *.spec
