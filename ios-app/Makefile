# Build iLinux.app (iOS arm64 UIKit Terminal + Metal Display Shell),
# iLinux.ipa, and rootless + rootful Sileo .deb packages.
#
# Requires Xcode with iPhoneOS SDK (macOS host):
#   make MOLTENVK_FRAMEWORK=/path/to/MoltenVK.framework GUEST_LIBS_DIR=/path/to/guest-libs

# Support both macOS (Xcode xcrun) and on-device jailbroken iOS (clang + Theos/Procursus SDK).
HAS_XCRUN := $(shell command -v xcrun >/dev/null 2>&1 && echo 1 || echo 0)
ifeq ($(HAS_XCRUN),1)
IOS_SDK  ?= $(shell xcrun --sdk iphoneos --show-sdk-path)
CC_IOS   ?= xcrun --sdk iphoneos clang
else
IOS_SDK  ?= $(firstword $(wildcard /usr/share/SDKs/iPhoneOS*.sdk /var/jb/usr/share/SDKs/iPhoneOS*.sdk $(THEOS)/sdks/iPhoneOS*.sdk))
CC_IOS   ?= clang
endif
ARCH_FLG := -arch arm64 -miphoneos-version-min=14.0 $(if $(IOS_SDK),-isysroot $(IOS_SDK))

VERSION  := 0.9.10
APP_DIR  := build/Payload/iLinux.app
IPA_OUT  := build/iLinux.ipa
DEB_RH   := build/com.ilinux.ios_$(VERSION)_iphoneos-arm64e.deb
DEB_RL   := build/com.ilinux.ios_$(VERSION)_iphoneos-arm64.deb
DEB_RF   := build/com.ilinux.ios_$(VERSION)_iphoneos-arm.deb

# 1. ilinux-ios runtime helper sources (USB disabled on iOS; AMX + Metal GPU + Native OpenGLES + Audio enabled)
RT_DIR   := ..
RT_SRC   := $(RT_DIR)/src/main.c $(RT_DIR)/src/loader.c $(RT_DIR)/src/trap.c \
            $(RT_DIR)/src/gs.c $(RT_DIR)/src/fs.c $(RT_DIR)/src/sig.c \
            $(RT_DIR)/src/tty.c $(RT_DIR)/src/event.c $(RT_DIR)/src/net.c \
            $(RT_DIR)/src/proc.c $(RT_DIR)/src/thread.c $(RT_DIR)/src/epoll.c \
            $(RT_DIR)/src/dis.c $(RT_DIR)/src/inotify.c $(RT_DIR)/src/timerfd.c \
            $(RT_DIR)/src/signalfd.c $(RT_DIR)/src/posixtimer.c $(RT_DIR)/src/ptrace.c \
            $(RT_DIR)/src/shm.c $(RT_DIR)/src/vdso.c $(RT_DIR)/src/hostcall.c \
            $(RT_DIR)/src/mod_amx.c $(RT_DIR)/src/mod_gpu.c $(RT_DIR)/src/mod_gles.c \
            $(RT_DIR)/src/mod_audio.c $(RT_DIR)/src/raw.S
RT_CFLAGS := $(ARCH_FLG) -O1 -Wall -Wno-unused-function -Wno-comment \
             -DILX_IOS=1 -DILX_MOD_AMX=1 -DILX_MOD_GPU=1 -DILX_MOD_GLES=1 -DILX_MOD_AUDIO=1 -I$(RT_DIR)/src
DBT_OBJ  := build/dbt_arm64.o

# 2. UIKit + CoreText + Metal GUI App sources
APP_SRC  := src/main.m src/AppDelegate.m src/ILXSettings.m \
            src/ILXProcessSession.m src/ILXTerminalView.m \
            src/ILXMetalCanvasView.m src/ILXSettingsViewController.m \
            src/ILXTerminalViewController.m
APP_CFLAGS := $(ARCH_FLG) -O2 -fobjc-arc -Wall -Wextra -Wno-unused-parameter -Isrc
APP_LDFLAGS := -framework UIKit -framework Foundation -framework CoreGraphics \
               -framework CoreText -framework QuartzCore -framework Metal \
               -framework AVFoundation -framework AudioToolbox

MOLTENVK_FRAMEWORK ?=
GUEST_LIBS_DIR     ?= ../guest-libs

all: $(IPA_OUT) debs

$(DBT_OBJ): $(RT_DIR)/src/dbt_arm64.c $(RT_DIR)/src/dbt_arm64.h $(RT_DIR)/src/ilx.h $(RT_DIR)/src/ios_compat.h
	@mkdir -p build
	$(CC_IOS) $(subst -O1,-O2,$(RT_CFLAGS)) -c $(RT_DIR)/src/dbt_arm64.c -o $@

$(APP_DIR)/ilinux-ios: $(RT_SRC) $(DBT_OBJ) $(RT_DIR)/src/ilx.h $(RT_DIR)/src/ios_compat.h $(RT_DIR)/src/hostcall.h
	@mkdir -p $(APP_DIR)
	$(CC_IOS) $(RT_CFLAGS) $(RT_SRC) $(DBT_OBJ) -Wl,-rpath,@executable_path/Frameworks -o $@ -pthread

$(APP_DIR)/iLinux: $(APP_SRC) src/*.h
	@mkdir -p $(APP_DIR)
	$(CC_IOS) $(APP_CFLAGS) $(APP_SRC) $(APP_LDFLAGS) -Wl,-rpath,@executable_path/Frameworks -o $@

bundle: $(APP_DIR)/iLinux $(APP_DIR)/ilinux-ios Info.plist $(RT_DIR)/ilx-ent.plist make_icons.py
	cp -f Info.plist $(APP_DIR)/Info.plist
	cp -f $(RT_DIR)/ilx-ent.plist $(APP_DIR)/ilx-ent.plist
	cp -f sign_on_device.sh $(APP_DIR)/sign_on_device.sh
	chmod +x $(APP_DIR)/sign_on_device.sh $(APP_DIR)/iLinux $(APP_DIR)/ilinux-ios
	python3 make_icons.py $(APP_DIR)
	@mkdir -p $(APP_DIR)/guest-libs
	@if [ -d "$(GUEST_LIBS_DIR)" ]; then \
	  cp -f $(GUEST_LIBS_DIR)/*.so $(GUEST_LIBS_DIR)/*.json $(APP_DIR)/guest-libs/ 2>/dev/null || true; \
	  if [ -d "$(GUEST_LIBS_DIR)/gles" ]; then \
	    rm -rf $(APP_DIR)/guest-libs/gles; \
	    cp -a $(GUEST_LIBS_DIR)/gles $(APP_DIR)/guest-libs/gles; \
	  fi; \
	  if [ -d "$(GUEST_LIBS_DIR)/gl4es" ]; then \
	    rm -rf $(APP_DIR)/guest-libs/gl4es; \
	    cp -a $(GUEST_LIBS_DIR)/gl4es $(APP_DIR)/guest-libs/gl4es; \
	  fi; \
	fi
	@if [ -n "$(MOLTENVK_FRAMEWORK)" ] && [ -d "$(MOLTENVK_FRAMEWORK)" ]; then \
	  mkdir -p $(APP_DIR)/Frameworks; \
	  rm -rf $(APP_DIR)/Frameworks/MoltenVK.framework; \
	  cp -R "$(MOLTENVK_FRAMEWORK)" $(APP_DIR)/Frameworks/MoltenVK.framework; \
	fi
	@if command -v ldid >/dev/null 2>&1; then \
	  ldid -S$(RT_DIR)/ilx-ent.plist $(APP_DIR)/iLinux; \
	  ldid -S$(RT_DIR)/ilx-ent.plist $(APP_DIR)/ilinux-ios; \
	  [ -f $(APP_DIR)/Frameworks/MoltenVK.framework/MoltenVK ] && \
	    ldid -S $(APP_DIR)/Frameworks/MoltenVK.framework/MoltenVK; \
	  echo "[signed with ldid]"; \
	else \
	  echo "[note] ldid not found on build host -- Sileo postinst / sign_on_device.sh will sign on device before first launch!"; \
	fi

$(IPA_OUT): bundle
	@rm -f $@
	cd build && zip -qry iLinux.ipa Payload
	@ls -lh $@

debs: bundle build_deb.sh
	bash build_deb.sh $(APP_DIR) build $(VERSION)

clean:
	rm -rf build

.PHONY: all bundle debs clean
