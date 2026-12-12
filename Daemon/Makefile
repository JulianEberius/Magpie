# make            build magpied and magpiectl for this machine into bin/
# make test       unit tests
# make emulated   bin/magpied-emulated, which also serves the fake audio CD (-device emulated; needs a C++ compiler)
# make cross      check that the daemon builds for Linux and Windows
# make dist       dist/magpied-$(VERSION)-linux-<arch>.tar.gz for amd64, arm64, armhf and 386

VERSION ?= 0.1
DIST_ARCHS = amd64 arm64 armhf 386

all:
	go build -o bin/ ./cmd/...

test:
	go vet ./... && go test ./...

emulated:
	go build -tags emulated -o bin/magpied-emulated ./cmd/magpied

cross:
	GOOS=linux   GOARCH=amd64 go build -o bin/linux-amd64/   ./cmd/...
	GOOS=linux   GOARCH=arm64 go build -o bin/linux-arm64/   ./cmd/...
	GOOS=linux   GOARCH=arm   go build -o bin/linux-arm/     ./cmd/...
	GOOS=linux   GOARCH=386   go build -o bin/linux-386/     ./cmd/...
	GOOS=windows GOARCH=amd64 go build -o bin/windows-amd64/ ./cmd/...
	GOOS=linux go vet ./...

# Each archive holds magpied, magpiectl, the systemd unit and install.sh.
# armhf is ARMv6 with hardware floating point, which runs on every 32-bit
# Raspberry Pi OS. CGO is off, so the binaries are static.
dist:
	rm -rf dist
	set -e; for arch in $(DIST_ARCHS); do \
		dir=dist/magpied-$(VERSION)-linux-$$arch; \
		mkdir -p $$dir; \
		goarch=$$arch; goarm=; \
		if [ $$arch = armhf ]; then goarch=arm; goarm=6; fi; \
		CGO_ENABLED=0 GOOS=linux GOARCH=$$goarch GOARM=$$goarm \
			go build -trimpath -ldflags "-s -w -X main.version=$(VERSION)" -o $$dir/ ./cmd/...; \
		cp systemd/magpied.service systemd/install.sh $$dir/; \
		COPYFILE_DISABLE=1 tar --no-xattrs -C dist -czf $$dir.tar.gz magpied-$(VERSION)-linux-$$arch; \
		rm -rf $$dir; \
	done
	cd dist && shasum -a 256 *.tar.gz > SHA256SUMS

clean:
	rm -rf bin dist

.PHONY: all test emulated cross dist clean
