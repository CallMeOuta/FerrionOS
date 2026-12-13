# Configuration file of the build system environment variables

-include .config

HOST_ARCH?=$(shell uname -m)

# Configuration
## Architecture to build FerrionOS for (x86_64, aarch64, or riscv64gc). Defaults to the host architecture
ARCH?=$(HOST_ARCH)
## Sub-device type for aarch64 if needed
BOARD?=
## Enable to use binary prefix (much faster)
PREFIX_BINARY?=1
## Optional local folder containing the three pinned *-install.tar.gz archives; checked before unpacking
PREFIX_ARCHIVE_MIRROR?=
## Pull cached container layers from the configured registry (off: build from pinned inputs)
PODMAN_CACHE_PULL?=0
## Enable to use up-to-date rust compiler (experimental, only available to Tier 2 targets)
## Even more experimental, add -Zbuild-std to cookbook.toml to allow compilation to Tier 3 targets
PREFIX_USE_UPSTREAM_RUST_COMPILER?=0
## Enable to use binary packages (much faster)
REPO_BINARY?=
## Name of the configuration to include in the image name e.g. desktop or server
CONFIG_NAME?=desktop
## Build appstream data for repo
REPO_APPSTREAM?=0
## Ignore errors when building the repo, attempt to build every package
REPO_NONSTOP?=0
## Do not update source repos, attempt to build in offline condition
REPO_OFFLINE?=0
## Do not strip debug info for local build
REPO_DEBUG?=0
ifeq ($(filter $(ARCH),x86_64 aarch64 riscv64gc),)
$(error Unsupported ARCH '$(ARCH)': choose x86_64, aarch64, or riscv64gc)
endif
## Select filesystem config
ifeq ($(BOARD),)
ifeq ($(wildcard config/$(ARCH)/$(CONFIG_NAME).toml),)
FILESYSTEM_CONFIG?=config/$(CONFIG_NAME).toml
else
FILESYSTEM_CONFIG?=config/$(ARCH)/$(CONFIG_NAME).toml
endif
else
FILESYSTEM_CONFIG?=config/$(ARCH)/$(BOARD)/$(CONFIG_NAME).toml
endif
## Codegen backend for host dev-profile Rust builds (cranelift by default; set to llvm to opt out; unsupported hosts skip the rustup component with a warning and fall back to llvm with a one-line notice)
HOST_RUST_BACKEND?=cranelift
ifeq ($(filter $(HOST_RUST_BACKEND),cranelift llvm),)
$(error Unsupported HOST_RUST_BACKEND '$(HOST_RUST_BACKEND)': choose cranelift or llvm)
endif
HOST_CARGO_CODEGEN_ENV=
HOST_CARGO=env -u RUSTUP_TOOLCHAIN -u CC -u TARGET $(if $(HOST_CARGO_CODEGEN_ENV),$(HOST_CARGO_CODEGEN_ENV) )cargo
## Filesystem size in MB (default comes from filesystem_size in the FILESYSTEM_CONFIG)
## FILESYSTEM_SIZE?=$(shell $(INSTALLER) --filesystem-size -c $(FILESYSTEM_CONFIG))
## Flags to pass to redoxfs-mkfs. Add --encrypt to set up disk encryption
REDOXFS_MKFS_FLAGS?=
## Verified boot for harddrive.img, 1 by default: its UEFI bootloader starts only the kernel and initfs signed with this build's key (scripts/verified-boot-sign.sh, which needs FUSE, OpenSSL 3 and python3). 0 builds an image whose bootloader verifies nothing and offers the boot environment editor. Not for live images
VERIFIED_BOOT?=1
## Directory outside the checkout where development signing keys are kept (mode 0700): verified-boot/, secure-boot/, release/. Never mounted into cook containers. Package builds still write build/id_ed25519.toml locally and images built here install build/id_ed25519.pub.toml as /etc/pkg/id_ed25519.pub.toml (RB8 isolates package signing; S15 limits shipped images to release keys)
FERRION_DEV_KEYS?=$(if $(XDG_DATA_HOME),$(XDG_DATA_HOME),$(HOME)/.local/share)/ferrionos/dev-keys
## Where the verified-boot development key pair is kept, made on first use
VERIFIED_BOOT_KEYS?=$(FERRION_DEV_KEYS)/verified-boot
## Where the UEFI Secure Boot development keys (PK, KEK, db) are kept by scripts/secure-boot-keys.sh
SECURE_BOOT_KEYS?=$(FERRION_DEV_KEYS)/secure-boot
## A PKCS#11 URI of an Ed25519 key on a hardware token, which then signs instead of the development key: release builds (see scripts/verified-boot-sign.sh)
VERIFIED_BOOT_SIGNER?=
## Include the image's AAC-LC decoder (libfdk_aac from fdk-aac-free) in FFmpeg, 1 by default. 0 omits fdk-aac-free and libfdk_aac from FFmpeg and the image
FFMPEG_AAC_LC?=1
export FFMPEG_AAC_LC
## Set to 1 to enable Podman build, any other value will disable it
PODMAN_BUILD?=1
## Set to 1 to put filesystem tools inside podman, any other value will install it to host
FSTOOLS_IN_PODMAN?=0
## Set to 1 if FUSE is not available and we are running in a container
FSTOOLS_NO_MOUNT?=0
## Enable sccache to speed up cargo builds
## only do this by default if this is inside podman
SCCACHE_BUILD?=$(shell [ -f /run/.containerenv ] && echo 1 || echo 0)
## Share one host-side sccache store across Podman container runs (0 by default; set to 1 to start ferrion-sccache-store on demand on 127.0.0.1)
SCCACHE_SHARED?=0
ifeq ($(filter $(SCCACHE_SHARED),0 1),)
$(error Unsupported SCCACHE_SHARED '$(SCCACHE_SHARED)': choose 0 or 1)
endif
## Directory for the shared sccache store, token (mode 0600), lock files and cached objects (empty defaults to the main checkout's build/sccache-shared via git common dir when SCCACHE_SHARED=1 on the host)
SCCACHE_SHARED_DIR?=
## Loopback port for ferrion-sccache-store (0 picks an ephemeral port; a busy fixed port falls back to the private cache)
SCCACHE_SHARED_PORT?=0
## Size cap in bytes for the shared sccache store (default 40 GiB)
SCCACHE_SHARED_MAX_BYTES?=42949672960
## The containerfile to use for the Podman base image
CONTAINERFILE?=podman/redox-base-containerfile

# Per host variables
NPROC=nproc
SED=sed
FIND=find
REPO_BIN=./target/release/repo

ifneq ($(PODMAN_BUILD),1)
FSTOOLS_IN_PODMAN=0
HOST_RUSTC_VV := $(shell env -u RUSTUP_TOOLCHAIN rustc -vV)
HOST_TARGET := $(patsubst host:%,%,$(filter host:%,$(subst host: ,host:,$(HOST_RUSTC_VV))))
ifeq ($(HOST_RUST_BACKEND),cranelift)
HOST_RUST_SYSROOT := $(shell env -u RUSTUP_TOOLCHAIN rustc --print sysroot)
ifneq ($(if $(findstring nightly,$(HOST_RUSTC_VV)),$(wildcard $(HOST_RUST_SYSROOT)/lib/rustlib/$(HOST_TARGET)/codegen-backends/*rustc_codegen_cranelift*)),)
HOST_CARGO_CODEGEN_ENV := CARGO_UNSTABLE_CODEGEN_BACKEND=true CARGO_PROFILE_DEV_CODEGEN_BACKEND=cranelift
else
$(info HOST_RUST_BACKEND=cranelift unavailable for $(HOST_TARGET); falling back to llvm)
endif
endif
# x86_64 linux hosts have all toolchains
ifeq ($(PREFIX_BINARY),1)
ifeq ($(HOST_TARGET),aarch64-unknown-linux-gnu)
	ifneq ($(ARCH),aarch64)
	ifneq ($(ARCH),x86_64)
        $(info The $(ARCH) binary prefix is only built for x86_64 Linux hosts)
		PREFIX_BINARY=0
	endif
	endif
else ifeq ($(HOST_TARGET),x86_64-unknown-linux-gnu)
else
    $(info The $(ARCH) binary prefix is only built for Linux hosts)
	PREFIX_BINARY=0
endif
endif
endif

ifeq ($(SCCACHE_BUILD),1)
ifeq (,$(shell command -v sccache))
    $(info sccache not found in PATH)
	SCCACHE_BUILD=0
endif
endif

ifeq ($(REPO_APPSTREAM),1)
	export COOKBOOK_APPSTREAM=true
endif
ifeq ($(REPO_NONSTOP),1)
	export COOKBOOK_NONSTOP=true
endif
ifeq ($(REPO_OFFLINE),1)
	export COOKBOOK_OFFLINE=true
endif
ifeq ($(REPO_DEBUG),1)
	export COOKBOOK_NOSTRIP=true
	export COOKBOOK_DEBUG=true
#TODO: blocked by an open upstream relibc bug
#	export PROFILE=debug
#	export RUSTCFLAGS="-Cdebuginfo=2"
endif

UNAME := $(shell uname)
ifeq ($(UNAME),Darwin)
	FUMOUNT=umount
	NPROC=sysctl -n hw.ncpu
	SED=gsed
	FIND=gfind
	VB_AUDIO=coreaudio
	VBM=/Applications/VirtualBox.app/Contents/MacOS/VBoxManage
else ifeq ($(UNAME),FreeBSD)
	FIND=gfind
	FUMOUNT=sudo umount
	VB_AUDIO=pulse # To check, will probably be OSS on most setups
	VBM=VBoxManage
else ifeq ($(UNAME),Redox)
	PODMAN_BUILD=0
	export CARGO_NET_GIT_FETCH_WITH_CLI=true
# TODO: allow overriding to cross compiler toolchain when build server have one prebuilt
	HOSTED_REDOX=1
# Don't check for dependencies if you will be using Hosted FerrionOS
	SKIP_CHECK_TOOLS=1
ifneq ($(shell which repo),)
	REPO_BIN=repo
endif
else
	# Detect which version of the fusermount binary is available.
	ifneq (, $(shell which fusermount3))
		FUMOUNT=fusermount3 -u
	else
		FUMOUNT=fusermount -u
	endif

	VB_AUDIO=pulse
	VBM=VBoxManage
endif

# Automatic variables
ROOT=$(CURDIR)
export RUST_COMPILER_RT_ROOT=$(ROOT)/rust/src/llvm-project/compiler-rt
export TESTBIN?=
RUNNING_IN_PODMAN=$(shell [ -f /run/.containerenv ] && echo 1 || echo 0)
ifeq ($(PODMAN_BUILD),1)
# Don't check for dependencies if you will be using Podman
SKIP_CHECK_TOOLS=1
ifeq ($(RUNNING_IN_PODMAN),1)
$(info Please unset PODMAN_BUILD=1 in .config!)
else
ifeq ($(SCCACHE_SHARED),1)
ifeq ($(SCCACHE_SHARED_DIR),)
SCCACHE_SHARED_GIT_COMMON := $(shell git rev-parse --git-common-dir 2>/dev/null)
ifneq ($(SCCACHE_SHARED_GIT_COMMON),)
SCCACHE_SHARED_REPO_ROOT := $(abspath $(SCCACHE_SHARED_GIT_COMMON)/..)
ifneq ($(filter %/build/worktrees,$(patsubst %/,%,$(dir $(SCCACHE_SHARED_REPO_ROOT)))),)
ifneq ($(wildcard $(abspath $(SCCACHE_SHARED_REPO_ROOT)/../../../.git)),)
SCCACHE_SHARED_REPO_ROOT := $(abspath $(SCCACHE_SHARED_REPO_ROOT)/../../..)
endif
endif
SCCACHE_SHARED_DIR := $(SCCACHE_SHARED_REPO_ROOT)/build/sccache-shared
else
SCCACHE_SHARED_DIR := $(abspath build/sccache-shared)
endif
endif
endif
endif
endif

ALLOW_FSTOOLS?=0
ifeq ($(FSTOOLS_IN_PODMAN),0)
ifeq ($(RUNNING_IN_PODMAN),0)
ALLOW_FSTOOLS=1
endif
endif

## Fontconfig cache generator used when building images (defaults to scripts/fc-cache-container.sh when Podman is enabled)
ifeq ($(PODMAN_BUILD),1)
FC_CACHE?=scripts/fc-cache-container.sh
else
FC_CACHE?=fc-cache
endif
export FC_CACHE

## GSettings schema compiler used when building images (defaults to scripts/glib-compile-schemas-container.sh when Podman is enabled)
ifeq ($(PODMAN_BUILD),1)
GLIB_COMPILE_SCHEMAS?=scripts/glib-compile-schemas-container.sh
else
GLIB_COMPILE_SCHEMAS?=glib-compile-schemas
endif
export GLIB_COMPILE_SCHEMAS

## Userspace variables
ifeq ($(ARCH),riscv64gc)
	export TARGET=riscv64gc-unknown-redox
	export GNU_TARGET=riscv64-unknown-redox
else
	export TARGET=$(ARCH)-unknown-redox
	export GNU_TARGET=$(ARCH)-unknown-redox
endif
BUILD=build/$(ARCH)/$(CONFIG_NAME)
FW_VARS?=$(BUILD)/fw_vars.bin
MOUNT_DIR=$(BUILD)/filesystem
FSTOOLS=build/fstools
INSTALLER=$(FSTOOLS)/bin/redox_installer
REDOXFS=$(FSTOOLS)/bin/redoxfs
REDOXFS_MKFS=$(FSTOOLS)/bin/redoxfs-mkfs
INSTALLER_OPTS=--cookbook=. --config-name=$(CONFIG_NAME)
INSTALLER_FEATURES=
REDOXFS_FEATURES=
COOKBOOK_OPTS="--filesystem=$(FILESYSTEM_CONFIG)"
ifeq ($(REPO_BINARY),1)
INSTALLER_OPTS+=--repo-binary
COOKBOOK_OPTS+=--repo-binary
endif
ifeq ($(FSTOOLS_NO_MOUNT),1)
INSTALLER_OPTS+=--no-mount
INSTALLER_FEATURES=--no-default-features --features installer
REDOXFS_FEATURES= --no-default-features --features std,log
endif

REPO_TAG=$(BUILD)/repo.tag
FSTOOLS_TAG=build/fstools.tag
export BOARD FIND

ifeq ($(SCCACHE_BUILD),1)
	export CC_WRAPPER:=sccache
	export RUSTC_WRAPPER:=$(CC_WRAPPER)
endif

ifeq ($(HOSTED_REDOX),1)
FSTOOLS_TAG=
endif

## If Podman is being used, a container is required
ifeq ($(PODMAN_BUILD),1)
CONTAINER_TAG=build/container.tag
else
CONTAINER_TAG=
endif
