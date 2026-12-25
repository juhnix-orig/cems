# Optional CEMS extension. Copy into the main CEMS source directory.
# Either use "make -f emsMysql.mk emsMysql" or include this file in Makefile.
# MariaDB Connector/C can connect to MariaDB and MySQL servers.
CC ?= gcc
CFLAGS ?= -I. -I/usr/local/include -O2 -g -std=c11 -Wall -Wextra
MYSQL_CFLAGS ?= $(shell mariadb_config --cflags 2>/dev/null)
MYSQL_LIBS ?= $(shell mariadb_config --libs 2>/dev/null)
BINDIR ?= /usr/local/bin
CONFDIR ?= /usr/local/etc
SYSTEMD_DIR ?= /etc/systemd/system

.PHONY: install-mysql clean-mysql test-mysql
emsMysql: emsMysql.o mysqlOps.o mysqlDb.o
	$(CC) $(CFLAGS) $(LDFLAGS_MYSQL) -o $@ $^ $(MYSQL_LIBS) -lm -lrt

emsMysql.o: emsMysql.c mysqlOps.h mysqlDb.h ems.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

mysqlDb.o: mysqlDb.c mysqlDb.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(MYSQL_CFLAGS) -MMD -MP -c -o $@ $<

mysqlOps.o: mysqlOps.c mysqlOps.h ems.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

# No setuid bit; service reads the shared memory and runs as root as before.
# Do not overwrite an existing working config or auto-enable the service.
install-mysql: emsMysql
	install -m 0755 emsMysql $(DESTDIR)$(BINDIR)/emsMysql
	install -m 0644 emsMysql.service $(DESTDIR)$(SYSTEMD_DIR)/emsMysql.service
	@if [ ! -e "$(DESTDIR)$(CONFDIR)/emsMysql.cfg" ]; then \
		install -m 0600 emsMysql.cfg "$(DESTDIR)$(CONFDIR)/emsMysql.cfg"; \
	else echo "Keeping existing emsMysql.cfg"; fi

test-mysql: mysqlOps.o
	$(CC) $(CPPFLAGS) $(CFLAGS) -I. tests/test_mysqlOps.c mysqlOps.o -o test_mysqlOps -lm
	./test_mysqlOps emsMysql.cfg
	$(CC) -Itests/mock $(CPPFLAGS) $(CFLAGS) -I. tests/test_mysqlDelivery.c mysqlDb.c tests/mock/mysqlMock.c mysqlOps.o -o test_mysqlDelivery -lm -lrt
	./test_mysqlDelivery emsMysql.cfg

clean-mysql:
	rm -f emsMysql emsMysql.o mysqlOps.o mysqlDb.o emsMysql.d mysqlOps.d mysqlDb.d test_mysqlOps test_mysqlDelivery

-include emsMysql.d mysqlOps.d mysqlDb.d
