CC = cc
CFLAGS = -std=c11 -O2 -Wall -Wextra -ffp-contract=off
PROGRAMS = focus-pen yupei-lid thermal
all: $(PROGRAMS)
focus-pen yupei-lid: bus.h
focus-pen yupei-lid: LDLIBS += -lsystemd
yupei-lid: hinge.h
yupei-lid: LDLIBS += -lm
thermal: LDLIBS += -lm
$(PROGRAMS): %: %.c common.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LDFLAGS) $(LDLIBS) -o $@
clean:
	rm -f $(PROGRAMS) $(PROGRAMS:=.o)
.PHONY: all clean
