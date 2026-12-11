CFLAGS = -Wall -Wextra -O1
PROBES = readtoc tocsizes bigreads pages

all: $(PROBES)

%: %.c reference.h
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(PROBES)

.PHONY: all clean
