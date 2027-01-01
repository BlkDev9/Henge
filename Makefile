# Light build: one clang call per file, no parallel jobs needed.
CC = clang
# -mcpu=apple-a14: the app's floor is A14/M1 (JIT and entitlements), and the ISA is the
# same Apple v8.5 core family from there on. Schedules the engine's own C code (refills,
# helpers, slow memop) for the big Apple cores; the JIT'd guest code is emitted, not compiled.
CFLAGS = -std=c11 -Wall -Wextra -O3 -g -mcpu=apple-a14 -Icore -Ihost -Idevices
B = build

CORE = $(B)/classify.o $(B)/amx.o $(B)/operands.o $(B)/translate.o $(B)/dispatch.o $(B)/mmu.o $(B)/memop.o \
       $(B)/exception.o $(B)/sysreg.o $(B)/machine.o $(B)/anchor.o $(B)/proc_scan.o $(B)/scroll_trace.o $(B)/trans_cache.o $(B)/jit_image.o
HOST = $(B)/jit_region.o $(B)/enter.o $(B)/disk.o $(B)/legacy_vmm.o $(B)/legacy_vmm_policy.o
DEV = $(B)/pvg_lite.o $(B)/pvg_metal.o $(B)/pvg_surface.o $(B)/gicv3.o $(B)/timer.o $(B)/pl011.o $(B)/pl031.o $(B)/cfg.o $(B)/serial.o $(B)/platform.o $(B)/bdif.o $(B)/pcie.o \
      $(B)/virtio.o $(B)/virtio_blk.o $(B)/virtio_net.o $(B)/virtio_input.o $(B)/virtio_snd.o $(B)/virtio_usb.o $(B)/virtio_balloon.o $(B)/xhci.o $(B)/vmapple.o $(B)/aes.o $(B)/aes_fast.o $(B)/pl061.o $(B)/metallib.o \
      $(B)/vtdec.o $(B)/vtdec_wire.o $(B)/vtdec_plist.o $(B)/vtdec_decode.o
ENGINE = $(CORE) $(HOST)
METAL_LIBS = -framework Foundation -framework QuartzCore -framework Metal -framework IOSurface -framework CoreGraphics -framework ImageIO -framework UniformTypeIdentifiers \
             -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework CoreFoundation

TESTS = $(B)/test_classify $(B)/test_jit_region $(B)/test_operands $(B)/test_jit $(B)/test_mem \
          $(B)/test_mmu $(B)/test_exc $(B)/test_devices $(B)/test_workload $(B)/test_boot27 $(B)/test_dt_fixup $(B)/test_shutdown \
          $(B)/test_pvg_surface $(B)/test_pvg_mapper $(B)/test_usb_touchscreen \
          $(B)/test_net_wait $(B)/test_share $(B)/test_serial $(B)/test_platform \
          $(B)/test_trans_cache $(B)/test_legacy_vmm $(B)/test_aux_nvram $(B)/test_vtdec $(B)/test_proc_scan $(B)/test_aot \
          $(B)/test_jit_image $(B)/test_code_hash

all: $(TESTS) $(B)/hengevm $(B)/hengevm-ref $(B)/hvsparse

# Mac-only test tool: the same machine with the CPU on Hypervisor.framework, for comparing runs.
$(B)/hengevm-ref: host/hvf_ref.c host/hvf_ref.entitlements $(ENGINE) $(DEV)
	$(CC) $(CFLAGS) host/hvf_ref.c $(ENGINE) $(DEV) -framework Hypervisor $(METAL_LIBS) -o $@
	codesign -s - -f --entitlements host/hvf_ref.entitlements $@

# Mac-only graphics device (ParavirtualizedGraphics.framework, as QEMU uses it).
# Built for an older deployment target: the framework's memory callbacks are
# marked obsolete in macOS 27 without a documented replacement.
$(B)/pvg_metal.o: devices/pvg_metal.m devices/*.h core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -fobjc-arc -Wno-unused-parameter -Wno-deprecated-declarations -c $< -o $@
$(B)/pvg_mac.o: devices/pvg_mac.m devices/*.h core/*.h host/*.h | $(B)
	$(CC) -fobjc-arc -O3 -g -Wall -mmacosx-version-min=15.2 -Icore -Ihost -Idevices -c $< -o $@

# User-mode NAT for the NIC: Homebrew's libslirp (brew install libslirp).
SLIRP_CFLAGS = $(shell pkg-config --cflags slirp)
SLIRP_LIBS = $(shell pkg-config --libs slirp)
$(B)/net_slirp.o: host/net_slirp.c host/*.h devices/*.h core/*.h | $(B)
	$(CC) $(CFLAGS) $(SLIRP_CFLAGS) -c $< -o $@
$(B)/dns_proxy.o: host/dns_proxy.c host/dns_proxy.h core/machine.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

RB = $(B)/restore
RESTORE_PKGS = libplist-2.0 libusbmuxd-2.0 libimobiledevice-1.0 libimobiledevice-glue-1.0 libtatsu-1.0 libzip libcurl
RESTORE_CFLAGS = -O3 -w -DHAVE_CONFIG_H -Ithird_party/restore_config -Ithird_party -Ithird_party/libusb-1.0 \
                 -Ithird_party/libirecovery/include $(shell pkg-config --cflags $(RESTORE_PKGS) 2>/dev/null)
RESTORE_LIBS = $(shell pkg-config --libs $(RESTORE_PKGS) 2>/dev/null) -lz
IRECV_SRC = third_party/libirecovery/src/libirecovery.c
MUXD_SRC = $(wildcard third_party/usbmuxd/src/*.c)
IDR_SRC = $(wildcard third_party/idevicerestore/src/*.c)
RESTORE_OBJ = $(patsubst third_party/%.c,$(RB)/%.o,$(IRECV_SRC) $(MUXD_SRC) $(IDR_SRC))

# The helper that runs inside macOS on a virtual Mac (share.c serves it to the guest).
$(B)/henge-agent: tools/henge-agent.m
	@mkdir -p $(B)
	env -u SDKROOT -u IPHONEOS_DEPLOYMENT_TARGET xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=12.0 -fobjc-arc -Wall -Wextra -O3 -framework AppKit -framework Carbon -framework IOKit -framework InputMethodKit -framework CoreGraphics -framework ImageIO -framework IOSurface -framework ServiceManagement $< -o $@
	codesign -f -s - $@

# Guest-side native-touch companion: publishes Henge's emulated USB touchscreen.
$(B)/henge-touch-agent: tools/henge-touch-agent.swift tools/native-touch/*.swift
	@mkdir -p $(B)
	env -u SDKROOT -u IPHONEOS_DEPLOYMENT_TARGET xcrun --sdk macosx swiftc -parse-as-library -target arm64-apple-macos15.0 -O tools/henge-touch-agent.swift tools/native-touch/*.swift -o $@
	codesign -f -s - $@

# Repackage on each invocation so changed signing settings cannot reuse an old profile.
.PHONY: native-touch-package-force
$(B)/henge-touch-agent.tar.gz: $(B)/henge-touch-agent $(B)/henge-agent tools/package_native_touch.py native-touch-package-force
	python3 tools/package_native_touch.py --binary $< --sharing-binary $(B)/henge-agent --output $@

$(B)/native_touch.o: host/native_touch.c host/native_touch.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

# The session test's copy: its 0.8-second cadence needs a short ready window.
$(B)/native_touch_test.o: host/native_touch.c host/native_touch.h | $(B)
	$(CC) $(CFLAGS) -DHV_TOUCH_READY_SECONDS=0.3 -c $< -o $@

# Compressed in the app: tools that sign an IPA would try to sign a bare Mach-O too.
$(B)/henge-agent.gz: $(B)/henge-agent
	gzip -9 -n -c $< > $@

$(B)/kwindow_probe.o: host/kwindow_probe.c host/kwindow_probe.h
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/share.o: host/share.c host/share.h host/native_touch.h
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/hengevm: host/main.c $(ENGINE) $(DEV) $(B)/pvg_mac.o $(B)/net_slirp.o $(B)/net_wait.o $(B)/dns_proxy.o $(B)/share.o $(B)/kwindow_probe.o $(B)/native_touch.o $(B)/audio_mac.o $(B)/vm.o $(B)/snapshot.o $(B)/dt_fixup.o $(B)/usb_host.o $(B)/mac-restore/libhengerestore.a
	$(CC) $(CFLAGS) host/main.c $(ENGINE) $(DEV) $(B)/pvg_mac.o $(B)/net_slirp.o $(B)/net_wait.o $(B)/dns_proxy.o $(B)/share.o $(B)/kwindow_probe.o $(B)/native_touch.o $(B)/audio_mac.o $(B)/vm.o $(B)/snapshot.o $(B)/dt_fixup.o $(B)/usb_host.o $(B)/mac-restore/libhengerestore.a -lz -lcompression -framework Foundation -framework CFNetwork -framework Security -framework SystemConfiguration -framework IOKit $(SLIRP_LIBS) -framework AudioToolbox -framework ParavirtualizedGraphics -framework Metal -framework IOSurface \
	    -framework Foundation -framework CoreGraphics -framework ImageIO -framework UniformTypeIdentifiers -framework CoreFoundation \
	    -framework AppKit -framework QuartzCore -framework VideoToolbox -framework CoreMedia -framework CoreVideo -o $@

# mmu.c: no SIMD (hv_tlb_refill runs with the guest's SIMD registers live).
$(B)/mmu.o: core/mmu.c core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -mgeneral-regs-only -c $< -o $@
# The AES fast status reads run in the same no-SIMD context (hv_mem_fast_device, core/mmu.c).
$(B)/aes_fast.o: devices/aes_fast.c devices/aes.h devices/gicv3.h core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -mgeneral-regs-only -c $< -o $@
$(B)/%.o: core/%.c core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/%.o: host/%.c host/*.h core/*.h devices/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/enter.o: host/enter.S core/chain_layout.h core/gic_layout.h
$(B)/%.o: host/%.S | $(B)
	$(CC) -c $< -o $@
$(B)/%.o: devices/%.c devices/*.h core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/test_classify: tests/test_classify.c tests/classify_cases.s $(B)/classify.o $(B)/amx.o
	$(CC) $(CFLAGS) $^ -o $@
$(B)/test_jit_region: tests/test_jit_region.c $(B)/jit_region.o
	$(CC) $(CFLAGS) $^ -o $@
$(B)/test_operands: tests/test_operands.c tests/operand_cases.s $(B)/operands.o
	$(CC) $(CFLAGS) $^ -o $@
$(B)/test_mmu: tests/test_mmu.c $(ENGINE)
	$(CC) $(CFLAGS) tests/test_mmu.c $(ENGINE) -o $@

# The translation pipeline's stages on the same code (cold decode, plan replay, pre-placed), plus
# the AOT pass (HV_AOT). The bench programs run through the whole pipeline; argv adds real
# binaries: build/test_aot /usr/lib/dyld.
$(B)/test_aot: tests/test_aot.c tests/bench_programs.S tests/harness.S tests/harness.h $(ENGINE)
	$(CC) $(CFLAGS) -Itests tests/test_aot.c tests/bench_programs.S tests/harness.S $(ENGINE) -o $@

# Translated-code density on real arm64 binaries (nothing runs): build/density <mach-o>...
$(B)/density: tests/density.c $(ENGINE)
	$(CC) $(CFLAGS) tests/density.c $(ENGINE) -o $@

# The placed-code image (HV_JIT_IMAGE): capture a machine's placed blocks, flush, restore, and
# check what comes back runs the same words with this boot's slots and chains.
$(B)/test_jit_image: tests/test_jit_image.c tests/jit_programs.S tests/harness.S tests/harness.h $(ENGINE)
	$(CC) $(CFLAGS) -Itests tests/test_jit_image.c tests/jit_programs.S tests/harness.S $(ENGINE) -o $@

# The code-check hash (HV_CODE_CHECK): the note/check pair and the page hash's own shape.
$(B)/test_code_hash: tests/test_code_hash.c $(ENGINE)
	$(CC) $(CFLAGS) tests/test_code_hash.c $(ENGINE) -o $@

# The code-page hash's candidates on the same bytes (nothing asserted): the serial chain it was,
# the four-accumulator FNV form, and the CRC32 unit one and four chains a time.
$(B)/bench_code_hash: tests/bench_code_hash.c | $(B)
	$(CC) $(CFLAGS) tests/bench_code_hash.c -o $@

# The translation cache's turn-over at device scale: fill it and force turn-overs, and the phases
# the engine prints say where the time is (bench_turnover [arena MB] [entries] [turn-overs]).
$(B)/bench_turnover: tests/bench_turnover.c core/trans_cache.c core/trans_cache.h | $(B)
	$(CC) $(CFLAGS) tests/bench_turnover.c core/trans_cache.c -o $@

$(B)/test_shutdown: tests/test_shutdown.c $(ENGINE)
	$(CC) $(CFLAGS) $^ -o $@

# Native app lifecycle with real devices and networking; no restore assets.
$(B)/test_dns_lifecycle: tests/test_dns_lifecycle.c $(B)/dns_proxy.o
	$(CC) $(CFLAGS) $^ -o $@

$(B)/test_net_wait: tests/test_net_wait.c $(B)/net_wait.o
	$(CC) $(CFLAGS) $^ -o $@

$(B)/test_share: tests/test_share.c $(B)/share.o $(B)/native_touch.o
	$(CC) $(CFLAGS) $^ -o $@

$(B)/test_vm_lifecycle: tests/test_vm_lifecycle.c ios/Henge/Native/henge-vm.c $(ENGINE) $(DEV) $(B)/vm.o $(B)/dt_fixup.o $(B)/snapshot.o $(B)/audio_mac.o $(B)/net_slirp.o $(B)/net_wait.o $(B)/dns_proxy.o $(B)/share.o $(B)/usb_host.o
	$(CC) $(CFLAGS) -Iios/Henge/Native $^ $(SLIRP_LIBS) $(METAL_LIBS) -framework AudioToolbox -lcompression -o $@

test-vm-lifecycle: $(B)/test_vm_lifecycle
	$(B)/test_vm_lifecycle
.PHONY: test-vm-lifecycle

$(B)/test_pvg_lifecycle: tests/test_pvg_lifecycle.m $(ENGINE) $(DEV)
	$(CC) $(CFLAGS) -fobjc-arc $^ $(METAL_LIBS) -o $@

$(B)/test_pvg_surface: tests/test_pvg_surface.c devices/pvg_surface.c devices/pvg_surface.h | $(B)
	$(CC) $(CFLAGS) tests/test_pvg_surface.c devices/pvg_surface.c -o $@

$(B)/test_pvg_mapper: tests/test_pvg_mapper.c $(ENGINE) $(B)/gicv3.o $(B)/pvg_lite.o
	$(CC) $(CFLAGS) -Wno-unused-parameter $^ -framework CoreFoundation -o $@

test-pvg-surface: $(B)/test_pvg_surface
	$(B)/test_pvg_surface

test-pvg: $(B)/test_pvg_surface $(B)/test_pvg_mapper $(B)/test_pvg_lifecycle
	$(B)/test_pvg_surface
	$(B)/test_pvg_mapper
	$(B)/test_pvg_lifecycle
.PHONY: test-pvg-surface test-pvg

$(B)/hvsparse: tools/hvsparse_main.c host/hvsparse.c host/diskgrow.c host/hvsparse.h | $(B)
	$(CC) $(CFLAGS) -fblocks tools/hvsparse_main.c host/hvsparse.c host/diskgrow.c -lz -lcompression -o $@

# Block-level tests: test_X.c plus X_programs.S, run natively and through the JIT.
$(B)/test_devices: tests/test_devices.c tests/devices_programs.S tests/harness.S tests/harness.h $(ENGINE) $(DEV)
	$(CC) $(CFLAGS) -Itests tests/test_devices.c tests/devices_programs.S tests/harness.S $(ENGINE) $(DEV) $(METAL_LIBS) -o $@
# The device-tree identity rewrite, on crafted blobs (no machine needed).
$(B)/test_dt_fixup: tests/test_dt_fixup.c host/dt_fixup.c host/dt_fixup.h devices/platform.c devices/platform.h devices/serial.c devices/serial.h | $(B)
	$(CC) $(CFLAGS) tests/test_dt_fixup.c host/dt_fixup.c devices/platform.c devices/serial.c -o $@
# The serial a machine reports from its ECID (no machine needed).
$(B)/test_serial: tests/test_serial.c devices/serial.c devices/serial.h | $(B)
	$(CC) $(CFLAGS) tests/test_serial.c devices/serial.c -o $@
# Account compatibility: the verified vmm-present handler shape and the process policy (no machine needed).
$(B)/test_legacy_vmm: tests/test_legacy_vmm.c host/legacy_vmm_policy.c host/legacy_vmm.h | $(B)
	$(CC) $(CFLAGS) -Icore tests/test_legacy_vmm.c host/legacy_vmm_policy.c -o $@
# The identities a Mac reports (serial, board serial, UUID, ROM) from its ECID (no machine needed).
$(B)/test_platform: tests/test_platform.c devices/platform.c devices/platform.h devices/serial.c devices/serial.h | $(B)
	$(CC) $(CFLAGS) tests/test_platform.c devices/platform.c devices/serial.c -o $@
# Metadata-only translation cache dump/replay (no JIT bytes, no machine needed).
$(B)/test_trans_cache: tests/test_trans_cache.c core/trans_cache.c core/trans_cache.h | $(B)
	$(CC) $(CFLAGS) tests/test_trans_cache.c core/trans_cache.c -o $@

$(B)/test_proc_scan: tests/test_proc_scan.c core/proc_scan.c core/proc_scan.h | $(B)
	$(CC) $(CFLAGS) tests/test_proc_scan.c core/proc_scan.c -o $@
# The failed-boot record in a Mac's NVRAM (auxiliary.bin's "3VVN" store), on a crafted image (no machine needed).
$(B)/test_aux_nvram: tests/test_aux_nvram.c host/diskgrow.c host/hvsparse.h | $(B)
	$(CC) $(CFLAGS) tests/test_aux_nvram.c host/diskgrow.c -o $@
# Debug tool: what a Mac's auxiliary storage (auxiliary.bin) holds -- the NVRAM the guest wrote,
# malformed banks included, which Clear Errors refuses to touch (tools/auxdump.c).
$(B)/auxdump: tools/auxdump.c host/diskgrow.c host/hvsparse.h | $(B)
	$(CC) $(CFLAGS) tools/auxdump.c -o $@
# The host's hardware video decoder (VideoToolbox): a frame encoded here, decoded back through the
# engine; the vtpv wire (the answers, the reply writer and the binary property lists).
$(B)/test_vtdec: tests/test_vtdec.c devices/vtdec_decode.c devices/vtdec_decode.h devices/vtdec_wire.c \
                 devices/vtdec_plist.c devices/vtdec.h devices/vtdec_wire.h devices/vtdec_plist.h | $(B)
	$(CC) $(CFLAGS) tests/test_vtdec.c devices/vtdec_decode.c devices/vtdec_wire.c devices/vtdec_plist.c \
	      -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework CoreFoundation -o $@
$(B)/test_%: tests/test_%.c tests/%_programs.S tests/harness.S tests/harness.h $(ENGINE)
	$(CC) $(CFLAGS) -Itests tests/test_$*.c tests/$*_programs.S tests/harness.S $(ENGINE) -o $@

test: all
	@ulimit -s 65520; for t in $(TESTS); do echo "== $$t"; $$t || exit 1; done # a test keeps a whole HvCpu (2 MB of TLB and more) on its stack

$(B):
	mkdir -p $(B)

clean:
	rm -rf $(B)

# A name defined twice where both copies compile -- what a merge does when it keeps a function, a case
# label or a property from both sides -- is a compile error, and the archive build stops at the first
# one after the whole engine has compiled. tools/check_merge_duplicates.py lists them all in a second.
merge-check:
	python3 tools/check_merge_duplicates.py

.PHONY: all test clean merge-check

# ---- iOS: the engine as a static library for the Henge app (ios/) ----
# make ios-lib -> build/ios/libhengevm.a. Networking links the arm64 iOS builds
# of libslirp and glib that ios/scripts/fetch_deps.sh builds into ios/deps; see ios/README.md.
IOS_SDK_NAME ?= iphoneos
IOS_SDK = $(shell xcrun --sdk $(IOS_SDK_NAME) --show-sdk-path)
IOS_TARGET = $(if $(filter iphonesimulator,$(IOS_SDK_NAME)),arm64-apple-ios17.0-simulator,arm64-apple-ios17.0)
IOS_CC = xcrun --sdk $(IOS_SDK_NAME) clang -target $(IOS_TARGET) -isysroot $(IOS_SDK)
# ios/deps/include/slirp holds libslirp's headers once ios/scripts/fetch_deps.sh has built them.
IOS_DEPS ?= $(CURDIR)/ios/deps
# The iPhoneOS 27.1 SDK's Foundation/NSURL.h imports <Foundation/NSURLHandle.h> and the SDK no longer
# ships it, so every iPhoneOS compile of a file that imports Foundation needs the empty stand-in in
# ios/compat/include (the app targets get the same path from ios/project.yml). The engine's C is fine
# either way; tl/'s Objective-C and devices/pvg_metal.m are not.
IOS_COMPAT = -I$(CURDIR)/ios/compat/include
IOS_CFLAGS = -std=c11 -Wall -Wextra -O3 -g -mcpu=apple-a14 -Icore -Ihost -Idevices -I$(IOS_DEPS)/include/slirp $(IOS_COMPAT)
IB ?= $(if $(filter iphonesimulator,$(IOS_SDK_NAME)),build/ios-sim,build/ios)
IOS_STUBS ?= 0
IOS_SRC = $(wildcard core/*.c) host/prof_ios.c host/jit_region.c host/disk.c host/vm.c host/legacy_vmm.c host/legacy_vmm_policy.c host/snapshot.c host/dt_fixup.c host/net_wait.c host/dns_proxy.c host/share.c host/native_touch.c host/audio_mac.c host/hvsparse.c host/diskgrow.c host/usb_host.c \
          $(filter-out devices/pvg_mac.m,$(wildcard devices/*.c))
ifneq ($(IOS_STUBS),1)
IOS_SRC += host/net_slirp.c
endif
IOS_OBJ = $(patsubst %.c,$(IB)/%.o,$(IOS_SRC)) $(IB)/host/enter.o $(IB)/devices/pvg_metal.o

$(IB)/core/mmu.o: core/mmu.c core/*.h host/*.h devices/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -mgeneral-regs-only -c $< -o $@
$(IB)/devices/aes_fast.o: devices/aes_fast.c devices/aes.h devices/gicv3.h core/*.h host/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -mgeneral-regs-only -c $< -o $@
$(IB)/%.o: %.c core/*.h host/*.h devices/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -c $< -o $@
$(IB)/devices/pvg_metal.o: devices/pvg_metal.m devices/*.h core/*.h host/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -fobjc-arc -Wno-unused-parameter -Wno-deprecated-declarations -c $< -o $@
$(IB)/host/enter.o: host/enter.S core/chain_layout.h core/gic_layout.h
	@mkdir -p $(dir $@)
	$(IOS_CC) -c $< -o $@
$(IB)/libhengevm.a: $(IOS_OBJ)
	rm -f $@
	xcrun --sdk $(IOS_SDK_NAME) libtool -static -o $@ $(IOS_OBJ)
# The translation layer (tl/) for the app's experimental Mac apps: its loader and disk-image reader, not the toy AppKit.
TL_SRC = tl/loader/tl_loader.c tl/loader/tl_bundle.m tl/loader/tl_stubs.m tl/loader/tl_tlv.S tl/dmg/udif.c tl/dmg/volume.c tl/dmg/hfsplus.c tl/dmg/apfs.c tl/dmg/appinfo.c
TL_IOS_OBJ = $(patsubst %,$(IB)/%.o,$(TL_SRC))
# Henge's AppKit, for Mac apps with windows, and the table of its C symbols (made from these objects).
TL_SHIM = $(wildcard tl/shim/appkit/*.m)
TL_SHIM_IOS_OBJ = $(patsubst %,$(IB)/%.o,$(TL_SHIM))
$(IB)/tl/%.o: tl/% tl/loader/*.h tl/dmg/*.h tl/shim/appkit/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_COMPAT) -O3 -g -Wall -Wno-unused-parameter -fblocks $(if $(filter %.m,$<),-fobjc-arc) -c $< -o $@
$(IB)/tl/shim/hk_symbols.c: $(TL_SHIM_IOS_OBJ) tl/shim/tools/hk_symbols.sh
	@mkdir -p $(dir $@)
	tl/shim/tools/hk_symbols.sh $@ $(TL_SHIM_IOS_OBJ)
$(IB)/tl/shim/hk_symbols.o: $(IB)/tl/shim/hk_symbols.c
	$(IOS_CC) -c $< -o $@
$(IB)/libhengetl.a: $(TL_IOS_OBJ) $(TL_SHIM_IOS_OBJ) $(IB)/tl/shim/hk_symbols.o
	rm -f $@
	xcrun --sdk $(IOS_SDK_NAME) libtool -static -o $@ $(TL_IOS_OBJ) $(TL_SHIM_IOS_OBJ) $(IB)/tl/shim/hk_symbols.o
ios-lib: $(IB)/libhengevm.a $(IB)/libhengetl.a
.PHONY: ios-lib

# Link stand-ins for builds without the external dependencies: the iOS
# Simulator, and a device checkout that has not run ios/scripts/fetch_deps.sh.
$(IB)/stub-net.o: tools/netstub.c host/net_slirp.h host/install.h devices/virtio_usb.h devices/virtio_net.h core/machine.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -c $< -o $@
$(IB)/stub-rppairing.o: tools/rppairing_stub.c ios/Henge/Native/HuskRPPairing.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -Iios/Henge/Native -c $< -o $@
$(IB)/libhengerestore.a: $(IB)/stub-net.o
	rm -f $@
	xcrun --sdk $(IOS_SDK_NAME) ar rcs $@ $^
$(IB)/libhusk_rppairing.a: $(IB)/stub-rppairing.o
	rm -f $@
	xcrun --sdk $(IOS_SDK_NAME) ar rcs $@ $^
ios-sim-lib:
	$(MAKE) ios-lib IOS_SDK_NAME=iphonesimulator IOS_STUBS=1 IB=build/ios-sim
	$(MAKE) build/ios-sim/libhengerestore.a build/ios-sim/libhusk_rppairing.a IOS_SDK_NAME=iphonesimulator IOS_STUBS=1 IB=build/ios-sim
	printf 'static int henge_stub_placeholder;\n' > build/ios-sim/stub.c
	xcrun --sdk iphonesimulator clang -target arm64-apple-ios17.0-simulator -c build/ios-sim/stub.c -o build/ios-sim/stub.o
	for l in libslirp libglib-2.0 libintl libpcre2-8; do \
	  rm -f build/ios-sim/$$l.a; \
	  xcrun --sdk iphonesimulator ar rcs build/ios-sim/$$l.a build/ios-sim/stub.o; \
	done
.PHONY: ios-sim-lib

# The app's glue to it (ios/Henge/Native/henge-tl.c) on the Mac: import a disk image, describe what it holds, run a program.
$(B)/test_tl_glue: tests/test_tl_glue.c ios/Henge/Native/henge-tl.c $(TL_SRC) host/jit_region.c | $(B)
	$(CC) $(CFLAGS) -fblocks -Iios/Henge/Native tests/test_tl_glue.c ios/Henge/Native/henge-tl.c $(filter-out %.m,$(TL_SRC)) host/jit_region.c \
	  -x objective-c -fobjc-arc tl/loader/tl_bundle.m tl/loader/tl_stubs.m -framework Foundation -lz -lbz2 -lcompression -o $@
# The glue for Mac apps with windows (ios/Henge/Native/henge-tl-app.m) on the Mac, against Henge's AppKit as tl/
# builds it: test_tl_app APP SNAPDIR [SECONDS] runs the app and draws its windows to PNG files.
$(B)/test_tl_app: tests/test_tl_app.m ios/Henge/Native/henge-tl-app.m ios/Henge/Native/henge-tl.c $(TL_SRC) host/jit_region.c tl/shim/appkit/*.m tl/shim/appkit/*.h | $(B)
	$(MAKE) -C tl build/tlios
	$(CC) $(CFLAGS) -fblocks -Iios/Henge/Native tests/test_tl_app.m -x objective-c -fobjc-arc ios/Henge/Native/henge-tl-app.m -x none \
	  ios/Henge/Native/henge-tl.c $(filter-out %.m,$(TL_SRC)) host/jit_region.c -x objective-c -fobjc-arc tl/loader/tl_bundle.m tl/loader/tl_stubs.m -x none \
	  tl/build/shim/*.o tl/build/shim/hk_symbols.c -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics \
	  -framework CoreText -framework ImageIO -framework IOSurface -framework CoreVideo -framework UniformTypeIdentifiers \
	  -lz -lbz2 -lcompression -o $@
# Sample Mac programs for the app's Mac apps screen, as a disk image (read by the same import path as anyone's).
$(B)/tl-samples.dmg: tests/tl/exit3.c tl/tests/hello.c tl/tests/fnd.m tl/tests/swifty.swift tl/tests/cxx.cpp tl/tests/fw.m tl/tests/fwapp.m | $(B)
	env -u SDKROOT -u IPHONEOS_DEPLOYMENT_TARGET make -C tl build/hello build/fnd build/swifty build/cxx build/FW.app/Contents/MacOS/fwapp # Mac programs: not the iOS SDK of the Xcode build that runs this
	rm -rf $(B)/tl-samples $@ && mkdir -p $(B)/tl-samples
	cp tl/build/hello "$(B)/tl-samples/Hello (C)"
	cp tl/build/fnd "$(B)/tl-samples/Foundation sample"
	cp tl/build/swifty "$(B)/tl-samples/Swift sample"
	cp tl/build/cxx "$(B)/tl-samples/C++ sample"
	ditto tl/build/FW.app "$(B)/tl-samples/Framework sample.app"
# hdiutil now and then returns 1 on a CI runner (the image's devices are still settling) with nothing to fix in the
# inputs, and -quiet hid the reason: a failed IPA build said only "make: *** [build/tl-samples.dmg] Error 1". Three
# tries, each detaching and removing what the last one left, and it says why when it really cannot make the image.
#
# The retry lines say "error:" so package_ipa.sh's failure greps show them with the tool's own message just above.
# Printed plainly they matched no grep at all, and the 4ae5f47 run's printed tail showed only xcodebuild's summary:
# nothing said which step of this recipe failed or what the tool answered.
#
# Two tools, because -fs HFS+ stopped working. This recipe asked for an HFS+ volume from the day it was written, and
# on macOS 27 hdiutil cannot make one at all: after the deprecation warning it answers "hdiutil: create failed - No such
# file or directory" whatever the folder holds, and three tries change nothing, so the pre-build script stopped the
# whole IPA build on a step that is only here to ship some samples. Nothing needs HFS+ specifically: the app reads an
# image with its own reader (tl/dmg), which takes the first APFS volume as readily as an HFS+ one, and both tools
# without -fs write APFS. So each tool is tried with its own default filesystem, `diskutil image create from` first
# where the system has it (macOS 26 replaced hdiutil create -srcfolder with it, and 27 deprecates hdiutil outright),
# then hdiutil's create -srcfolder for the older Macs where diskutil image does not exist. Both failing says so and
# exits 1: an image that is not there cannot be bundled, and a blank one is not silently left in its place.
	@made=0; \
	major=$$(sw_vers -productVersion 2>/dev/null | cut -d. -f1); \
	for maker in hdiutil diskutil; do \
	  	for try in 1 2 3 4 5; do \
	    	hdiutil detach "/Volumes/Henge Samples" -force >/dev/null 2>&1; \
    rm -f "$@"; \
    if [ "$$maker" = diskutil ]; then \
      diskutil image create from --volumeName "Henge Samples" --format UDZO "$(B)/tl-samples" "$@"; \
    else \
      hdiutil create -srcfolder "$(B)/tl-samples" -volname "Henge Samples" -format UDZO "$@"; \
    fi; \
	    if [ -s "$@" ]; then made=1; break; fi; \
	    echo "error: $$maker could not make $(B)/tl-samples.dmg (try $$try of 3)" >&2; sleep 3; \
	  done; \
	  if [ "$$made" = 1 ]; then break; fi; \
	done; \
	if [ "$$made" != 1 ]; then echo "error: $(B)/tl-samples.dmg was not created: neither diskutil image create from nor hdiutil create -srcfolder would write it" >&2; exit 1; fi
	xattr -c $@ # codesign refuses an app holding a file with Finder information

$(B)/tl-exit3: tests/tl/exit3.c | $(B)
	$(CC) -target arm64-apple-macos13 -O1 $< -o $@
test-tl-glue: $(B)/test_tl_glue $(B)/tl-exit3
	make -C tl all test-dmg >/dev/null
	$(B)/test_tl_glue
	$(B)/test_tl_glue exit3
.PHONY: test-tl-glue

# The restore stack, built from the same sources and with the same stand-ins as iOS.
$(B)/mac-restore/libhengerestore.a: tools/build_ios_restore.sh host/libusb_shim.c host/install.c host/curl_shim.m $(wildcard third_party/*/src/*.c) $(wildcard third_party/libirecovery/src/*.c)
	nice -n 10 tools/build_ios_restore.sh mac

# The installer: libirecovery, usbmuxd and idevicerestore (third_party, vendored
# sources) linked against host/libusb_shim.c, so they restore the virtual Mac
# through its USB port the way Virtualization.framework's installer does.
# Mac build: the libraries they need come from Homebrew (libimobiledevice,
# libtatsu, libplist, libzip).
$(RB)/libirecovery/%.o: third_party/libirecovery/%.c
	@mkdir -p $(dir $@)
	$(CC) $(RESTORE_CFLAGS) -DPACKAGE_VERSION='"1.3.1-henge"' -c $< -o $@
$(RB)/usbmuxd/%.o: third_party/usbmuxd/%.c
	@mkdir -p $(dir $@)
	$(CC) $(RESTORE_CFLAGS) -DPACKAGE_NAME='"usbmuxd"' -DPACKAGE_VERSION='"1.1.1-henge"' -Dmain=usbmuxd_main -Dlog_level=usbmuxd_log_level -c $< -o $@
$(RB)/idevicerestore/%.o: third_party/idevicerestore/%.c
	@mkdir -p $(dir $@)
	$(CC) $(RESTORE_CFLAGS) -Ithird_party/idevicerestore/src -DIDEVICERESTORE_NOMAIN -DPACKAGE_NAME='"idevicerestore"' -DPACKAGE_VERSION='"1.0.0-henge"' -c $< -o $@
$(B)/libusb_shim.o: host/libusb_shim.c host/*.h devices/*.h | $(B)
	$(CC) $(CFLAGS) -Ithird_party -c $< -o $@
$(B)/install.o: host/install.c host/*.h devices/*.h | $(B)
	$(CC) $(CFLAGS) $(RESTORE_CFLAGS) -c $< -o $@
restore-objs: $(RESTORE_OBJ)
.PHONY: restore-objs

$(B)/test_native_touch: tests/test_native_touch.c host/native_touch.c host/native_touch.h host/share.c host/share.h | $(B)
	$(CC) $(CFLAGS) -DHV_TOUCH_ABSENT_SECONDS=0.3 -DHV_TOUCH_SETUP_SECONDS=1.2 tests/test_native_touch.c host/native_touch.c host/share.c -o $@

$(B)/test_native_touch_session: tests/test_native_touch_session.swift tests/native_touch_session_stub.swift ios/Henge/NativeTouchSession.swift $(B)/native_touch_test.o
	xcrun --sdk macosx swiftc -parse-as-library -import-objc-header host/native_touch.h tests/test_native_touch_session.swift tests/native_touch_session_stub.swift ios/Henge/NativeTouchSession.swift $(B)/native_touch_test.o -o $@

test-native-touch: $(B)/test_native_touch $(B)/test_native_touch_session
	./$(B)/test_native_touch
	./$(B)/test_native_touch_session
.PHONY: test-native-touch

$(B)/test_guest_connection: tests/test_guest_connection.swift tools/native-touch/GuestConnection.swift | $(B)
	xcrun --sdk macosx swiftc -swift-version 6 -strict-concurrency=complete -warnings-as-errors -parse-as-library $^ -o $@

test-guest-connection: $(B)/test_guest_connection
	python3 tests/test_guest_connection.py $(B)/test_guest_connection
.PHONY: test-guest-connection

$(B)/test_scroll_fingers: ios/Henge/ScrollFingers.swift ios/Henge/ScrollWheel.swift tests/test_scroll_fingers.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-scroll: $(B)/test_scroll_fingers
	$(B)/test_scroll_fingers
.PHONY: test-scroll

# Session-owned display routing, independent of JIT, Metal and a connected monitor.
$(B)/test_display_targets: ios/Henge/DisplayTargetSelection.swift tests/test_display_targets.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@
# Apple Account compatibility's profile: the generator's rules, persistence, and the env hand-off.
$(B)/test_software_identity: ios/Henge/SoftwareIdentity.swift tests/test_software_identity.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

# The router's hand-off to the engine, with the engine call recorded instead of made.
$(B)/test_display_router: ios/Henge/DisplayRouter.swift ios/Henge/DisplayTargetSelection.swift tests/test_display_router.swift tests/display_engine_stub.h | $(B)
	xcrun --sdk macosx swiftc -import-objc-header tests/display_engine_stub.h $(filter %.swift,$^) -o $@

# Which external screen shows the Mac before iOS 27, for any order of session and plug events.
$(B)/test_external_screen_plan: ios/Henge/ExternalScreenPlan.swift tests/test_external_screen_plan.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

# The glue: fake screens and a real router, to check what each screen is told and what the engine draws.
$(B)/test_legacy_external_display: ios/Henge/LegacyExternalDisplay.swift ios/Henge/ExternalScreenPlan.swift ios/Henge/MacPresentation.swift ios/Henge/DisplayRouter.swift ios/Henge/DisplayTargetSelection.swift tests/test_legacy_external_display.swift tests/display_engine_stub.h | $(B)
	xcrun --sdk macosx swiftc -import-objc-header tests/display_engine_stub.h $(filter %.swift,$^) -o $@

# Info.plist must declare the external display scene role with ExternalDisplaySceneDelegate, or iOS 17-26 never offer the display.
$(B)/test_scene_manifest: tests/test_scene_manifest.swift | $(B)
	xcrun --sdk macosx swiftc -parse-as-library $^ -o $@

test-display-routing: $(B)/test_display_targets $(B)/test_display_router $(B)/test_external_screen_plan $(B)/test_legacy_external_display $(B)/test_scene_manifest
	$(B)/test_display_targets
	$(B)/test_display_router
	$(B)/test_external_screen_plan
	$(B)/test_legacy_external_display
	$(B)/test_scene_manifest ios/Henge/Info.plist ios/Henge/ExternalDisplaySceneDelegate.swift
.PHONY: test-display-routing

test-software-identity: $(B)/test_software_identity
	$(B)/test_software_identity
.PHONY: test-software-identity

# What the JIT setup tells the user and when it retries by itself, for each kind of network path and helper error.
$(B)/test_jit_advice: ios/Henge/JIT/JITNetworkAdvice.swift tests/test_jit_advice.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-jit-advice: $(B)/test_jit_advice
	$(B)/test_jit_advice
.PHONY: test-jit-advice

# The host identity table and the icon-snapping for the guest's About This Mac.
$(B)/test_device_identity: ios/Henge/DeviceIdentity.swift tests/test_device_identity.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-identity: $(B)/test_device_identity
	$(B)/test_device_identity
.PHONY: test-identity

# Guest USB touchscreen research: protocol checks need no macOS image.
$(B)/test_usb_touchscreen: tests/test_usb_touchscreen.c $(ENGINE) $(DEV)
	$(CC) $(CFLAGS) $^ $(METAL_LIBS) -o $@

test-usb-touchscreen: $(B)/test_usb_touchscreen
	@mkdir -p $(B)/usb-touch-research
	./$(B)/test_usb_touchscreen
.PHONY: test-usb-touchscreen

# The emulated Touch Bar panel: its USB handshake and the strip's pixels.
$(B)/test_usb_touchbar: tests/test_usb_touchbar.c $(ENGINE) $(DEV)
	$(CC) $(CFLAGS) $^ $(METAL_LIBS) -o $@

test-usb-touchbar: $(B)/test_usb_touchbar
	./$(B)/test_usb_touchbar
.PHONY: test-usb-touchbar

# Physical keyboard shortcut mapping and focus-loss cleanup, without an iOS device.
$(B)/test_hardware_shortcuts: ios/Henge/HardwareShortcutMapper.swift tests/test_hardware_shortcuts.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-hardware-shortcuts: $(B)/test_hardware_shortcuts
	$(B)/test_hardware_shortcuts
.PHONY: test-hardware-shortcuts
