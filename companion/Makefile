CEGCC   ?= /opt/cegcc
CC      := $(CEGCC)/bin/arm-mingw32ce-gcc
WINDRES := $(CEGCC)/bin/arm-mingw32ce-windres
CFLAGS  := -O2 -Wall -DUNICODE -D_UNICODE
NETLIB  ?= -lwinsock
BUILD   ?= build

all: $(BUILD)/synccomp.exe
$(BUILD)/res.o: synccomp.rc res/*.ico
	@mkdir -p $(BUILD)
	$(WINDRES) synccomp.rc -O coff -o $@
$(BUILD)/synccomp.exe: src/synccomp.c src/resource.h $(BUILD)/res.o
	$(CC) $(CFLAGS) -o $@ src/synccomp.c $(BUILD)/res.o $(NETLIB) -lcoredll
clean:
	rm -rf $(BUILD)
