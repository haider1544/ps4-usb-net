.RECIPEPREFIX = >

TITLE       := PS4 USB Net
VERSION     := 01.00
BUILD_NUM   ?= 1
TITLE_ID    := BREW01352
CONTENT_ID  := IV0000-BREW01352_00-PS4USBNET0000000

TOOLCHAIN   := $(OO_PS4_TOOLCHAIN)
INTDIR      := build
LIBS        := -lSceNet -lc -lkernel -lSceNet -lc++ -lSceVideoOut

CPPFILES    := $(wildcard src/*.cpp)
OBJS        := $(patsubst src/%.cpp, $(INTDIR)/%.o, $(CPPFILES))

CFLAGS      := --target=x86_64-pc-freebsd12-elf -fPIC -funwind-tables -c -O2 -Wall -D_GNU_SOURCE -DAPP_BUILD_NUM=$(BUILD_NUM) -isysroot $(TOOLCHAIN) -isystem $(TOOLCHAIN)/include
CXXFLAGS    := --target=x86_64-pc-freebsd12-elf -fPIC -funwind-tables -c -O2 -Wall -std=gnu++17 -D_GNU_SOURCE -DAPP_BUILD_NUM=$(BUILD_NUM) -isysroot $(TOOLCHAIN) -isystem $(TOOLCHAIN)/include/c++/v1 -isystem $(TOOLCHAIN)/include
LDFLAGS     := -m elf_x86_64 -pie --script $(TOOLCHAIN)/link.x --eh-frame-hdr -L$(TOOLCHAIN)/lib $(LIBS) $(TOOLCHAIN)/lib/crt1.o

_mk := $(shell mkdir -p $(INTDIR) sce_sys/about sce_module)

all: $(CONTENT_ID).pkg

$(CONTENT_ID).pkg: pkg.gp4
> $(TOOLCHAIN)/bin/linux/PkgTool.Core pkg_build $< .

pkg.gp4: eboot.bin sce_sys/about/right.sprx sce_sys/param.sfo sce_sys/icon0.png sce_module/libc.prx sce_module/libSceFios2.prx
> $(TOOLCHAIN)/bin/linux/create-gp4 -out $@ --content-id=$(CONTENT_ID) --files "$^"

sce_sys/about/right.sprx:
> cp $(TOOLCHAIN)/samples/networking/sce_sys/about/right.sprx $@

sce_sys/icon0.png:
> cp $(TOOLCHAIN)/samples/networking/sce_sys/icon0.png $@

sce_module/libc.prx:
> cp $(TOOLCHAIN)/samples/networking/sce_module/libc.prx $@

sce_module/libSceFios2.prx:
> cp $(TOOLCHAIN)/samples/networking/sce_module/libSceFios2.prx $@

sce_sys/param.sfo: Makefile
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_new $@
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ APP_TYPE --type Integer --maxsize 4 --value 1
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ APP_VER --type Utf8 --maxsize 8 --value '$(VERSION)'
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ ATTRIBUTE --type Integer --maxsize 4 --value 0
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ CATEGORY --type Utf8 --maxsize 4 --value 'gd'
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ CONTENT_ID --type Utf8 --maxsize 48 --value '$(CONTENT_ID)'
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ SYSTEM_VER --type Integer --maxsize 4 --value 0
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ TITLE --type Utf8 --maxsize 128 --value '$(TITLE)'
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ TITLE_ID --type Utf8 --maxsize 12 --value '$(TITLE_ID)'
> $(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ VERSION --type Utf8 --maxsize 8 --value '$(VERSION)'

eboot.bin: $(OBJS)
> ld.lld $(OBJS) -o $(INTDIR)/ps4_usb_net.elf $(LDFLAGS)
> $(TOOLCHAIN)/bin/linux/create-fself -in=$(INTDIR)/ps4_usb_net.elf -out=$(INTDIR)/ps4_usb_net.oelf --eboot "eboot.bin" --paid 0x3800000000000011

$(INTDIR)/%.o: src/%.cpp
> clang++ $(CXXFLAGS) -o $@ $<

clean:
> rm -rf $(INTDIR) $(CONTENT_ID).pkg pkg.gp4 eboot.bin sce_sys/param.sfo
