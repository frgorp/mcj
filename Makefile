.PHONY: all build test jdk tarball install clean

PREFIX ?= $(HOME)/.local
JDK_DIR ?= $(CURDIR)/dist/mcj-jdk
TAR_FILE ?= $(CURDIR)/dist/mcj-jdk-linux-$(shell uname -m).tar.gz

all: build

build:
	cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
	cmake --build build -j"$$(nproc)"

test: build
	./tests/run_tests.sh

jdk: build
	bash scripts/package-jdk.sh --skip-build --out "$(JDK_DIR)"

tarball: build
	bash scripts/package-jdk.sh --skip-build --out "$(JDK_DIR)" --tar "$(TAR_FILE)"

install: jdk
	mkdir -p "$(PREFIX)/bin" "$(PREFIX)/share"
	bash scripts/package-jdk.sh --skip-build --out "$(PREFIX)/share/mcj-jdk"
	ln -sf "$(PREFIX)/share/mcj-jdk/bin/mcj" "$(PREFIX)/bin/mcj"
	@echo ""
	@echo "Installed mcj-jdk -> $(PREFIX)/share/mcj-jdk"
	@echo "Installed mcj     -> $(PREFIX)/bin/mcj"
	@echo "Activate drop-in JDK with:"
	@echo "  source $(PREFIX)/share/mcj-jdk/env.sh"

clean:
	rm -rf build dist
