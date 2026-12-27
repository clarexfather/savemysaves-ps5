PS5_HOST ?=
PS5_PORT ?= 9021

ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is undefined)
endif

ELF := Save-My-Saves.elf
INSTALL_ELF := install-tile.elf

APP_SRCS := \
	src/main.c \
	src/config.c \
	src/saves.c \
	src/meta_cache.c \
	src/https.c \
	src/gdrive.c \
	src/sync.c \
	src/updater.c

TP_SRCS := \
	third_party/cJSON.c \
	third_party/miniz.c

APP_OBJS := $(APP_SRCS:.c=.o)
TP_OBJS  := $(TP_SRCS:.c=.o)
OBJS     := $(APP_OBJS) $(TP_OBJS)

-include oauth.env

CFLAGS := -O2 -march=znver2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
          -Isrc -Ithird_party \
          -I/user/homebrew/include \
          -I$(PS5_PAYLOAD_SDK)/target/include

ifeq ($(strip $(SAVEMYSAVE_CLIENT_ID)),)
$(warning oauth.env missing or SAVEMYSAVE_CLIENT_ID is empty: built ELF will not have embedded Google OAuth credentials)
else
CFLAGS += -DSMS_DEFAULT_CLIENT_ID=\"$(SAVEMYSAVE_CLIENT_ID)\"
endif

ifeq ($(strip $(SAVEMYSAVE_CLIENT_SECRET)),)
$(warning oauth.env missing or SAVEMYSAVE_CLIENT_SECRET is empty: built ELF will not have embedded Google OAuth credentials)
else
CFLAGS += -DSMS_DEFAULT_CLIENT_SECRET=\"$(SAVEMYSAVE_CLIENT_SECRET)\"
endif

LDFLAGS := -L/user/homebrew/lib

LDADD := -lmbedtls -lmbedx509 -lmbedcrypto -leverest -lp256m -lkernel_sys -lpthread \
         -lSceIpmi -lSceAppInstUtil -lSceUserService -lSceSystemService

.PHONY: all clean deploy

all: $(ELF)

$(ELF): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDADD)

$(INSTALL_ELF): src/install_tile.c
	$(CC) -O2 -march=znver2 -Wall -Werror $(LDFLAGS) -lSceIpmi -lSceAppInstUtil -lSceUserService -lSceSystemService -o $@ $<

$(APP_OBJS): src/config.h src/saves.h src/gdrive.h src/sync.h src/https.h src/meta_cache.h src/updater.h
src/config.o: src/config.c $(wildcard oauth.env) Makefile
src/https.o: src/https.c src/ca_bundle.h
src/main.o: src/main.c src/webui.h src/qrcode_js.h src/icon0_png.h
third_party/cJSON.o: third_party/cJSON.c third_party/cJSON.h
third_party/miniz.o: third_party/miniz.c third_party/miniz.h

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(ELF) $(INSTALL_ELF) src/*.o third_party/*.o

deploy: $(ELF)
	@test -n "$(PS5_HOST)" || (echo "Usage: make deploy PS5_HOST=<PS5_IP>" && exit 1)
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $(ELF)
