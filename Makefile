.PHONY: test build build-linux build-freebsd build-all clean

BIN_DIR := bin

test:
	go test -v ./...

build:
	mkdir -p $(BIN_DIR)
	CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o $(BIN_DIR)/wimsy ./cmd/wimsy

build-linux:
	mkdir -p $(BIN_DIR)
	CGO_ENABLED=0 GOOS=linux GOARCH=amd64 go build -trimpath -ldflags="-s -w" -o $(BIN_DIR)/wimsy-linux-amd64 ./cmd/wimsy

build-freebsd:
	mkdir -p $(BIN_DIR)
	CGO_ENABLED=0 GOOS=freebsd GOARCH=amd64 go build -trimpath -ldflags="-s -w" -o $(BIN_DIR)/wimsy-freebsd-amd64 ./cmd/wimsy

build-all: build-linux build-freebsd

clean:
	rm -rf $(BIN_DIR)
