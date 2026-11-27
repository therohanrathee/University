UNAME_S := $(shell uname -s)

CC      := cc
CFLAGS  := -std=c11 -Wall -Wextra -Werror -pedantic -g -O2 -Iinclude
LDFLAGS :=

ifeq ($(UNAME_S),Linux)
	CFLAGS += -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE
else ifeq ($(UNAME_S),Darwin)
	CFLAGS += -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE
endif

TARGET  := os-shell
SRCS    := src/main.c \
           src/lexer.c \
           src/parser.c \
           src/jobs.c \
           src/executor.c \
           src/builtins.c \
           src/lineedit.c
OBJS    := $(patsubst src/%.c,build/%.o,$(SRCS))
DEPS    := $(OBJS:.o=.d)

.PHONY: all clean asan test valgrind help

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

build/%.o: src/%.c | build
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

build:
	mkdir -p build

asan: CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer -O1
asan: LDFLAGS += -fsanitize=address,undefined
asan: clean all

test: $(TARGET)
	bash tests/test_shell.sh ./$(TARGET)

valgrind: $(TARGET)
	@command -v valgrind >/dev/null 2>&1 || { echo "Valgrind not installed (run this target on your Kali Linux VM)."; exit 1; }
	valgrind --leak-check=full --show-leak-kinds=all --track-fds=yes ./$(TARGET) -c "ls > /dev/null; echo ok | cat"

clean:
	rm -rf build $(TARGET)

help:
	@echo "Targets:"
	@echo "  make          Build os-shell"
	@echo "  make asan     Build with AddressSanitizer & UBSan"
	@echo "  make test     Run automated integration tests"
	@echo "  make valgrind Run leak & open-FD checks (Linux/Kali)"
	@echo "  make clean    Remove build artifacts"

-include $(DEPS)
