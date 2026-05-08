CC      = gcc
CFLAGS  = -Wall -Wextra -g
TARGETS = oss user

.PHONY: all clean test
all: $(TARGETS)

oss: oss.o
	$(CC) $(CFLAGS) -o oss oss.o

user: user.o
	$(CC) $(CFLAGS) -o user user.o

.c.o:
	$(CC) $(CFLAGS) -c $<

oss.o:  oss.c shared.h
user.o: user.c shared.h

test: all
	bash test.sh

clean:
	rm -f $(TARGETS) *.o oss.log
