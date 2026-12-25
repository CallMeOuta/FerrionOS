# Configuration file of the Podman commands

# Configuration variables for running make in Podman
## Tag the podman image $IMAGE_TAG
IMAGE_TAG?=redox-base
export IMAGE_TAG
## Working Directory in Podman
CONTAINER_WORKDIR?=/mnt/redox

## Flag passed to the Podman volumes. :Z can be used only with SELinux
USE_SELINUX?=1
ifeq ($(USE_SELINUX),1)
PODMAN_VOLUME_FLAG=:Z
else
PODMAN_VOLUME_FLAG=
endif
export PODMAN_VOLUME_FLAG

# Cache layers to upstream's Docker Hub repository
PODMAN_CACHE=
PODMAN_CACHE_PATH?=docker.io/redoxos/$(IMAGE_TAG)-$(HOST_ARCH)

ifeq ($(PODMAN_CACHE_PULL),1)
PODMAN_CACHE+=--cache-from=$(PODMAN_CACHE_PATH)
endif

PODMAN_CACHE_PUSH?=0
ifeq ($(PODMAN_CACHE_PUSH),1)
PODMAN_CACHE+=--cache-to=$(PODMAN_CACHE_PATH)
endif

## Seconds after which Podman ends a build container that is still running (0 for no limit); interactive shells have none
PODMAN_BUILD_TIMEOUT?=43200

## Podman Home Directory
PODMAN_HOME=$(ROOT)/build/podman
## Podman command with its many arguments
PODMAN_VOLUMES=--volume $(ROOT):$(CONTAINER_WORKDIR)$(PODMAN_VOLUME_FLAG) --volume $(PODMAN_HOME):/root$(PODMAN_VOLUME_FLAG)
ifneq ($(PREFIX_ARCHIVE_MIRROR),)
PODMAN_VOLUMES+=--volume "$(abspath $(PREFIX_ARCHIVE_MIRROR)):/ferrion-toolchain-archives:ro"
PODMAN_CONFIG_MIRROR=--env PREFIX_ARCHIVE_MIRROR=/ferrion-toolchain-archives
endif
# The containers share the host's network, so sccache's default TCP server would be one
# server for every checkout, and a cache hit would write into the checkout that started it.
# A socket in the checkout's own container home gives each checkout its own server.
PODMAN_ENV=--env PATH=/root/.cargo/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin --env PODMAN_BUILD=0 --env SCCACHE_SERVER_UDS=/root/.sccache-server.sock --env SCCACHE_IDLE_TIMEOUT=0
PODMAN_CONFIG=--env ARCH=$(ARCH) --env BOARD=$(BOARD) --env CONFIG_NAME=$(CONFIG_NAME) --env FILESYSTEM_CONFIG=$(FILESYSTEM_CONFIG) --env PREFIX_BINARY=$(PREFIX_BINARY) \
	--env CI=$(CI) --env COOKBOOK_MAKE_JOBS=$(COOKBOOK_MAKE_JOBS) --env COOKBOOK_LOGS=$(COOKBOOK_LOGS) --env COOKBOOK_COMPRESSED=$(COOKBOOK_COMPRESSED) \
	--env COOKBOOK_VERBOSE=$(COOKBOOK_VERBOSE) --env COOKBOOK_VERBOSE_CMD=$(COOKBOOK_VERBOSE_CMD) \
	--env REPO_APPSTREAM=$(REPO_APPSTREAM) --env REPO_BINARY=$(REPO_BINARY) --env REPO_NONSTOP=$(REPO_NONSTOP) --env REPO_OFFLINE=$(REPO_OFFLINE) --env TESTBIN=$(TESTBIN) \
	--env HOSTED_REDOX=$(HOSTED_REDOX) --env PREFIX_USE_UPSTREAM_RUST_COMPILER=$(PREFIX_USE_UPSTREAM_RUST_COMPILER) --env COOKBOOK_CLEAN_TARGET=$(COOKBOOK_CLEAN_TARGET) --env COOKBOOK_CLEAN_BUILD=$(COOKBOOK_CLEAN_BUILD) \
	--env VERIFIED_BOOT=$(VERIFIED_BOOT) --env 'VERIFIED_BOOT_SIGNER=$(VERIFIED_BOOT_SIGNER)' --env FFMPEG_AAC_LC=$(FFMPEG_AAC_LC) --env HOST_RUST_BACKEND=$(HOST_RUST_BACKEND) $(PODMAN_CONFIG_MIRROR)
PODMAN_INTERACTIVE=--interactive $(shell test -t 0 && echo --tty)
PODMAN_OPTIONS=--rm --workdir $(CONTAINER_WORKDIR) $(PODMAN_INTERACTIVE) --cap-add SYS_ADMIN --device /dev/fuse --network=host --env TERM=$(TERM) --pids-limit=-1
ifeq ($(SCCACHE_SHARED),1)
PODMAN_RUN_HOOK_ARGS=--sccache-shared --sccache-store $(SCCACHE_SHARED_DIR) --sccache-port $(SCCACHE_SHARED_PORT) --sccache-max-bytes $(SCCACHE_SHARED_MAX_BYTES) --sccache-env-dir $(ROOT)/build
else
PODMAN_RUN_HOOK_ARGS=
endif
PODMAN_CONTAINER=$(PODMAN_OPTIONS) $(PODMAN_VOLUMES) $(PODMAN_ENV) $(PODMAN_CONFIG) $(IMAGE_TAG)
PODMAN_RUN=scripts/podman-run.sh $(PODMAN_RUN_HOOK_ARGS) -- --timeout=$(PODMAN_BUILD_TIMEOUT) $(PODMAN_CONTAINER)
PODMAN_SHELL=scripts/podman-run.sh $(PODMAN_RUN_HOOK_ARGS) -- $(PODMAN_CONTAINER)

container_shell: build/container.tag
ifeq ($(PODMAN_BUILD),1)
	$(PODMAN_SHELL) bash
else
	@echo PODMAN_BUILD=$(PODMAN_BUILD), please set it to 1 in mk/config.mk
endif

container_clean: FORCE
	rm -f build/container.tag
	@echo "If podman dir cannot be removed, remove with \"sudo rm\"."
	-rm -rf $(PODMAN_HOME) || true
	@echo "For complete clean of images and containers, use \"podman system reset\""
	-podman image rm --force $(IMAGE_TAG) || true

container_touch: FORCE
ifeq ($(PODMAN_BUILD),1)
	rm -f build/container.tag
	podman image exists $(IMAGE_TAG) || (echo "Image does not exist, it will be rebuilt during normal make."; exit 1)
	touch build/container.tag
else
	@echo PODMAN_BUILD=$(PODMAN_BUILD), container not required.
endif

container_kill: FORCE
	podman kill --latest --signal SIGKILL

## Remove all cached objects from $(SCCACHE_SHARED_DIR) when no store daemon is active (never deletes the store directory itself)
sccache-shared-wipe: FORCE
	@store="$(SCCACHE_SHARED_DIR)"; \
	if [ -z "$$store" ]; then \
		common="$$(git rev-parse --git-common-dir 2>/dev/null || true)"; \
		if [ -n "$$common" ]; then \
			repo_root="$$(realpath -m "$$common/..")"; \
			case "$$(dirname "$$repo_root")" in \
				*/build/worktrees) \
					outer="$$(realpath -m "$$repo_root/../../..")"; \
					if [ -e "$$outer/.git" ]; then repo_root="$$outer"; fi ;; \
			esac; \
			store="$$repo_root/build/sccache-shared"; \
		else \
			store="$$(realpath -m build/sccache-shared)"; \
		fi; \
	fi; \
	./target/release/ferrion-sccache-store wipe --store "$$store"

## Must match the value of CONTAINER_TAG in config.mk
build/container.tag: $(CONTAINERFILE) podman/rustinstall.sh
ifeq ($(PODMAN_BUILD),1)
	rm -f $@ $(FSTOOLS_TAG)
	mkdir -p $(PODMAN_HOME)
	@echo "Building Podman image. This may take some time."
	cat $(CONTAINERFILE) | podman build --file - $(PODMAN_VOLUMES) $(PODMAN_CACHE) --tag $(IMAGE_TAG)
	$(PODMAN_RUN) bash -e podman/rustinstall.sh
	mkdir -p build
	touch $@
	@echo "Podman ready!"
else
	@echo PODMAN_BUILD=$(PODMAN_BUILD), container not required.
endif

container_push: build/container.tag
	podman push $(IMAGE_TAG) $(PODMAN_CACHE_PATH)

KERNEL_PATH := recipes/core/kernel
KERNEL_PATH_SOURCE := $(ROOT)/$(KERNEL_PATH)/source
KERNEL_PATH_TARGET := $(ROOT)/$(KERNEL_PATH)/target/$(TARGET)

# TODO: make this work using `make debug.kernel` and remove this
kernel_debugger:
	@echo "Building and running gdbgui container..."
	podman build -t redox-kernel-debug -f $(ROOT)/podman/redox-gdb-containerfile $(ROOT)/podman
	podman run --rm -p 127.0.0.1:5000:5000 $(PODMAN_INTERACTIVE) --name redox-gdb \
		-v "$(KERNEL_PATH_TARGET)/build/kernel.sym:/kernel.sym" \
		-v "$(KERNEL_PATH_SOURCE)/src:/src" \
		redox-kernel-debug --gdb-cmd "gdb -ex 'set confirm off' \
			-ex 'add-symbol-file /kernel.sym' \
			-ex 'target remote host.containers.internal:1234'"
