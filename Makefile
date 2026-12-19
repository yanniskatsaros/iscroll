PREFIX ?= $(HOME)/.local
BIN := $(PREFIX)/bin/iscroll

.PHONY: dev release install uninstall clean

dev:
	zig build

release:
	zig build -Doptimize=ReleaseSafe

install:
	@if [ -x "$(BIN)" ]; then "$(BIN)" off >/dev/null 2>&1 || true; fi
	zig build -Doptimize=ReleaseSafe --prefix "$(PREFIX)"
	@if ! "$(BIN)" on; then \
		printf '\nOpening System Settings -> Privacy & Security -> Accessibility...\n'; \
		open "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"; \
	fi

uninstall:
	@if [ -x "$(BIN)" ]; then "$(BIN)" uninstall; fi
	rm -f "$(BIN)"

clean:
	rm -rf zig-out .zig-cache
