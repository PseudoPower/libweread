.PHONY: dev demo build test native
export GOCACHE := $(CURDIR)/.build/go-cache
PORT ?= 8080
# Go's build cache does not track changes to externally linked archives.
native_id = $(shell cat libweread/build/libweread*.a | cksum | cut -d' ' -f1)
with_lib = CGO_CFLAGS="-O2 -g -DWR_BUILD_$(native_id)"

dev: build
	./.build/weread -port $(PORT) -web webui

demo: build
	./.build/weread -port $(PORT) -web webui -demo

build: native
	$(with_lib) go build -o .build/weread ./backend

test: native
	ctest --test-dir libweread/build --output-on-failure
	$(with_lib) go test -race -count=1 ./...

native:
	cmake -S libweread -B libweread/build -DWEREAD_BUILD_TESTS=ON
	cmake --build libweread/build --parallel
