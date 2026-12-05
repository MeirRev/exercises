CC      ?= gcc
CFLAGS  ?= -Wall -Wextra -Werror -pthread -g
CFLAGS  += -Iinc
SRCS    = src/Deltaq.c src/Test_deltaq.c
HDRS    = inc/Deltaq.h

all: test_deltaq

test_deltaq: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) $(SRCS) -o $@

test_asan: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -fsanitize=address,undefined $(SRCS) -o $@

test_tsan: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -fsanitize=thread $(SRCS) -o $@

check: test_deltaq test_asan test_tsan
	./test_deltaq
	./test_asan
	./test_tsan

clean:
	rm -f test_deltaq test_asan test_tsan

.PHONY: all check clean
