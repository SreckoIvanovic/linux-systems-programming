TARGET := system_calls_demo
SRC := main.s
OBJ := build/main.o

NASM ?= nasm
CC ?= gcc
ASFLAGS ?= -f elf32
LDFLAGS ?= -m32 -nostartfiles -no-pie

.PHONY: all build run clean

all: build

build: $(TARGET)

$(OBJ): $(SRC)
	mkdir -p build
	$(NASM) $(ASFLAGS) $< -o $@

$(TARGET): $(OBJ)
	$(CC) $(LDFLAGS) $< -o $@

run: build
	./$(TARGET)

clean:
	rm -rf build $(TARGET) portfolio_demo
