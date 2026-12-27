.PHONY: all clean
.DELETE_ON_ERROR:

SOURCES = main.c config.c loader.c targets.c consumer.c workers.c decoder.c filepaths.c writer.c stats.c profile.c
HEADERS = $(wildcard include/*.h)

all: build/dio

build/vmlinux.h:
	mkdir -p build
	bpftool btf dump file /sys/kernel/btf/vmlinux format c > build/vmlinux.h.tmp
	mv build/vmlinux.h.tmp build/vmlinux.h

build/dio.bpf.o: dio.bpf.c include/dio.h build/vmlinux.h
	mkdir -p build
	clang -O2 -g -target bpf -D__TARGET_ARCH_x86 -Wall -Werror -Wno-missing-declarations -Iinclude -Ibuild -I/usr/include/x86_64-linux-gnu -c dio.bpf.c -o build/dio.bpf.o

build/dio.skel.h: build/dio.bpf.o
	bpftool gen skeleton build/dio.bpf.o > build/dio.skel.h.tmp
	mv build/dio.skel.h.tmp build/dio.skel.h

build/dio: $(SOURCES) $(HEADERS) build/dio.skel.h
	cc -O2 -g -std=c11 -Wall -Wextra -Werror -pthread -Iinclude -Ibuild $(SOURCES) -o build/dio -lbpf -lyaml -lyyjson

clean:
	rm -rf build
