# make            build magpied and magpiectl for this machine into bin/
# make test       unit tests
# make emulated   bin/magpied-emulated, which also serves the fake audio CD (-device emulated; needs a C++ compiler)
# make cross      check that the daemon builds for Linux and Windows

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
	GOOS=windows GOARCH=amd64 go build -o bin/windows-amd64/ ./cmd/...
	GOOS=linux go vet ./...

clean:
	rm -rf bin

.PHONY: all test emulated cross clean
