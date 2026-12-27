PS5_HOST ?= 192.168.0.132
PS5_PORT ?= 9021

ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is undefined)
endif

ELF := Save-My-Saves.elf
INSTALL_ELF := install-tile.elf

SRCS := \
	src/main.c \
	src/config.c \
	src/saves.c \
	src/meta_cache.c \
	src/https.c \
	src/gdrive.c \
	src/sync.c \
	src/updater.c \
	third_party/cJSON.c \
	third_party/miniz.c

OBJS := $(SRCS:.c=.o)

-include oauth.env

CFLAGS := -O2 -march=znver2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
          -Isrc -Ithird_party \
          -I/user/homebrew/include \
          -I$(PS5_PAYLOAD_SDK)/target/include

ifneq ($(SAVEMYSAVE_CLIENT_ID),)
CFLAGS += -DSMS_DEFAULT_CLIENT_ID=\"$(SAVEMYSAVE_CLIENT_ID)\"
endif
ifneq ($(SAVEMYSAVE_CLIENT_SECRET),)
CFLAGS += -DSMS_DEFAULT_CLIENT_SECRET=\"$(SAVEMYSAVE_CLIENT_SECRET)\"
endif

LDFLAGS := -L/user/homebrew/lib

LDADD := -lmbedtls -lmbedx509 -lmbedcrypto -leverest -lp256m -lkernel_sys -lpthread \
         -lSceIpmi -lSceAppInstUtil -lSceUserService -lSceSystemService

all: $(ELF) $(INSTALL_ELF)

$(ELF): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDADD)

$(INSTALL_ELF): src/install_tile.c
	$(CC) -O2 -Wall -Werror -lSceIpmi -lSceAppInstUtil -lSceUserService -lSceSystemService -o $@ $<

$(OBJS): src/config.h src/saves.h src/gdrive.h src/sync.h src/https.h src/meta_cache.h src/updater.h
src/https.o: src/https.c src/ca_bundle.h
src/main.o: src/main.c src/webui.h src/qrcode_js.h src/icon0_png.h

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(ELF) $(INSTALL_ELF)

deploy: $(ELF)
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $(ELF)
