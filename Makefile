# Builds a statically wrapped minipkg binary. Run on Fedora, next to minipkg.py.
PREFIX ?= /usr/local
CA := $(firstword $(wildcard /etc/pki/tls/certs/ca-bundle.crt /etc/ssl/certs/ca-certificates.crt))
BIN := dist/minipkg
RPMTOOLS := build/static/rpm build/static/rpmkeys build/static/rpmdb

.PHONY: all install clean

all: $(BIN)

venv/bin/pyinstaller:
	@command -v patchelf >/dev/null || { echo "patchelf is missing: sudo dnf install patchelf"; exit 1; }
	python3 -m venv --system-site-packages venv
	venv/bin/pip install --ignore-installed pyinstaller staticx

# the rpm tools run as separate processes, so each needs its own libraries
build/static/%: venv/bin/pyinstaller
	mkdir -p build/static
	venv/bin/staticx "$$(command -v $*)" $@

# PyInstaller first (intermediate), then staticx adds glibc and friends
$(BIN): minipkg.py $(RPMTOOLS)
	mkdir -p build/certs
	cp -L $(CA) build/certs/ca.crt
	venv/bin/pyinstaller --onefile --noconfirm --distpath build/dyn --name minipkg \
	  $(foreach t,$(RPMTOOLS),--add-binary "$(CURDIR)/$(t):bin") \
	  --add-data "$$(rpm --eval '%{_rpmconfigdir}'):rpm" \
	  --add-data "$(CURDIR)/build/certs/ca.crt:certs" \
	  minipkg.py
	mkdir -p dist
	venv/bin/staticx build/dyn/minipkg $@

# does not rebuild, so it is safe to run with sudo
install:
	test -x $(BIN) || { echo "run 'make' first"; exit 1; }
	install -Dm755 $(BIN) $(DESTDIR)$(PREFIX)/bin/minipkg

clean:
	rm -rf build dist venv *.spec
