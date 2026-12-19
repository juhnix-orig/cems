CC=gcc
#CFLAGS=-I. -std=c11 -Wall -Wextra -Werror -Wstrict-aliasing -pedantic -fmax-errors=5 \
#	-Wunreachable-code -Wcast-align -Wcast-qual -Wdisabled-optimization -Wformat=2 \
#	-Winit-self -Wlogical-op -Wmissing-include-dirs -Wredundant-decls -Wshadow \
#	-Wstrict-overflow=2 -Wswitch-default -Wundef -Wno-unused -Wno-variadic-macros \
#	-Wno-parentheses -fdiagnostics-show-option -O2
CFLAGS=-I. -std=c11 -Wall -Wextra -Werror -Wstrict-aliasing -fmax-errors=5 \
	-Wunreachable-code -Wcast-align -Wcast-qual -Wdisabled-optimization -Wformat=2 \
	-Winit-self -Wlogical-op -Wmissing-include-dirs -Wredundant-decls -Wshadow \
	-Wstrict-overflow=2 -Wswitch-default -Wundef -Wno-unused \
	-Wno-parentheses -fdiagnostics-show-option -g
LIBDIR = /usr/local/lib
LDFLAGS=-lrt -lpthread -L  ${LIBDIR}  -lMsbClientC -ljson-c -luuid
SEROBJS = emsResult.o crc.o emsSerio.o queue.o rx.o serial.o tx.o configure.o parser/parser.a
DECODEOBJS = emsDecode.o crc.o configure.o parser/parser.a
CMDOBJS = emsTransaction.o emsResult.o emsCommand.o emsCommandOps.o configure.o parser/parser.a
MONOBJS = emsMonitor.o emsCommandOps.o itoa.o
MQTTOBJS = emsMqtt.o emsMqttControl.o emsMqttCommand.o emsTransaction.o emsResult.o emsCommandOps.o configure.o mqtt.o parser/parser.a
MSBOBJS = emsMsb.o configure.o msb.o parser/parser.a
INFLUXOBJS = emsInflux.o influxOps.o configure.o parser/parser.a
SYSTEMDFILES = emsInflux.service  emsDecode.service  emsMqtt.service  emsMsb.service  emsSerio.service  ems.service
SVNDEV := -D'SVN_REV="$(shell svnversion -n .)"'
CFLAGS+= $(SVNDEV)
CFLAGS+=-I /usr/local/include
BINDIR = /usr/local/bin
CONFDIR = /usr/local/etc
DEPS=ems.h
.DEFAULT_GOAL := all
CFLAGS += -MMD -MP
-include $(wildcard *.d)

.PHONY: all clean install install-config install-tools install-systemd install-all tags

%.o: %.c $(DEPS)
	$(CC) -c -o $@ $< $(CFLAGS)

all:	emsSerio emsDecode emsMqtt emsMonitor emsCommand emsMsb emsInflux


emsSerio: $(SEROBJS)
	$(CC) -o $@ $^ $(CFLAGS) $(LDFLAGS)

emsDecode: $(DECODEOBJS)
	$(CC) -o $@ $^ $(CFLAGS) $(LDFLAGS)

emsMqtt: $(MQTTOBJS)
	$(CC) -o $@ $^ $(CFLAGS) $(LDFLAGS) -lmosquitto

emsInflux: $(INFLUXOBJS)
	$(CC) -o $@ $^ $(CFLAGS) $(LDFLAGS) -lcurl -lm

emsMsb: $(MSBOBJS)
	$(CC) -o $@ $^ $(CFLAGS) $(LDFLAGS) -lmosquitto

emsMonitor: $(MONOBJS)
	$(CC) -o $@ $^ $(CFLAGS) $(LDFLAGS)

emsCommand: $(CMDOBJS)
	$(CC) -o $@ $^ $(CFLAGS) $(LDFLAGS)

testmsb: testmsb.c
	$(CC) -o $@ $^ $(CFLAGS) $(LDFLAGS)

clean:
	rm -f *.o *.d emsSerio emsDecode emsMqtt emsMonitor emsCommand emsMsb emsInflux

tags:
	etags -l c -o TAGS *.c *.h

parser/parser.a:  parser/file.o parser/transform.o parser/parse.o parser/modify.o
	cd parser && make parser.a

install: emsSerio emsDecode emsMqtt emsCommand emsMsb emsMonitor emsInflux
	install $^ $(BINDIR)
	chmod +s $(addprefix $(BINDIR)/,$(filter-out emsInflux,$^))

install-config: ems.cfg
	install -m 0660 $^ $(CONFDIR)

install-tools: emsMonitor
	install emsMonitor $(BINDIR)
	chmod 755 $(BINDIR)/*

install-systemd: $(SYSTEMDFILES)
	cp -i $(SYSTEMDFILES) /etc/systemd/system/
	systemctl daemon-reload

install-all:
	make install
	make install-config
	make install-tools
	make install-systemd
