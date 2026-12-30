CC       ?= cc
CPPFLAGS ?=
CFLAGS   ?= -Wall -std=c11 -pedantic -O2 -flto
LDFLAGS  ?=
LIBS     ?= $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)

PREFIX ?= /usr/local
SBINDIR ?= $(PREFIX)/sbin
MANDIR ?= $(PREFIX)/share/man

# The NTP server (-S) is built in by default; set WITH_NTP=0 to build without
WITH_NTP ?= 1

# Prometheus metrics (-M) are built in by default; set WITH_METRICS=0 to build without
WITH_METRICS ?= 1

DEPFLAGS = -MMD -MP

OBJS = httpdate.o log.o utils.o
ifeq ($(WITH_NTP),1)
OBJS += ntpd.o
# override: these defines must survive a command-line CPPFLAGS=...
override CPPFLAGS += -DWITH_NTP
endif

ifeq ($(WITH_METRICS),1)
override CPPFLAGS += -DWITH_METRICS
endif

all: httpdate

httpdate: $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

# Local test suite first (no external network needed: synthetic servers on
# 127.0.0.1), then the network smoke test
check: httpdate
	./tests/run.sh

test: check
	./httpdate example.com example.net https://example.com

install: all
	install -d $(DESTDIR)$(SBINDIR) $(DESTDIR)$(MANDIR)/man8
	install -m 755 httpdate $(DESTDIR)$(SBINDIR)/httpdate
	install -m 644 httpdate.8 $(DESTDIR)$(MANDIR)/man8/httpdate.8

uninstall:
	rm -f $(DESTDIR)$(SBINDIR)/httpdate
	rm -f $(DESTDIR)$(MANDIR)/man8/httpdate.8

clean:
	rm -f httpdate *.o *.d

-include $(wildcard *.d)

.PHONY: all check clean install test uninstall
