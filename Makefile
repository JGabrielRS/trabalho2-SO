CC      = gcc
CFLAGS  = -O2 -Wall -Wextra -std=gnu11 -D_GNU_SOURCE
TARGET  = simulador
OBJS    = memory.o main.o

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c memory.h
	$(CC) $(CFLAGS) -c $<

run: $(TARGET)
	./$(TARGET) bench

test: $(TARGET)
	./$(TARGET) test

# Reserva 300 huge pages de 2MB (600MB). Requer root.
hugepages:
	sudo sysctl -w vm.nr_hugepages=300
	grep -i huge /proc/meminfo

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all run test hugepages clean
