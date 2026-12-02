#!/usr/bin/env python3
import argparse
import ctypes
import os
import subprocess
import sys
from pathlib import Path

MAX_DRM_NODES = 64
MAX_ICD_DIRS = 32
MAX_ICD_FILES = 64
MAX_PHYSICAL_DEVICES = 32
PROBE_TIMEOUT_SECONDS = 5.0

STANDARD_ICD_DIRS = (
    "/etc/vulkan/icd.d",
    "/usr/share/vulkan/icd.d",
    "/usr/local/share/vulkan/icd.d",
)


class VkInstanceCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("pApplicationInfo", ctypes.c_void_p),
        ("enabledLayerCount", ctypes.c_uint32),
        ("ppEnabledLayerNames", ctypes.c_void_p),
        ("enabledExtensionCount", ctypes.c_uint32),
        ("ppEnabledExtensionNames", ctypes.c_void_p),
    ]


class VkPhysicalDeviceProperties(ctypes.Structure):
    _fields_ = [
        ("apiVersion", ctypes.c_uint32),
        ("driverVersion", ctypes.c_uint32),
        ("vendorID", ctypes.c_uint32),
        ("deviceID", ctypes.c_uint32),
        ("deviceType", ctypes.c_uint32),
        ("deviceName", ctypes.c_char * 256),
        ("pipelineCacheUUID", ctypes.c_uint8 * 16),
        ("padding", ctypes.c_uint8 * 1024),
    ]


def fail(message):
    sys.stderr.write(f"qemu-venus-icd: {message}\n")
    sys.exit(1)


def probe_single_icd(icd_path):
    try:
        vk = ctypes.CDLL("libvulkan.so.1")
    except OSError as exc:
        sys.stderr.write(f"cannot load libvulkan.so.1: {exc}\n")
        return 2
    vk.vkCreateInstance.argtypes = [
        ctypes.POINTER(VkInstanceCreateInfo),
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_void_p),
    ]
    vk.vkCreateInstance.restype = ctypes.c_int32
    vk.vkEnumeratePhysicalDevices.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_uint32),
        ctypes.c_void_p,
    ]
    vk.vkEnumeratePhysicalDevices.restype = ctypes.c_int32
    vk.vkGetPhysicalDeviceProperties.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(VkPhysicalDeviceProperties),
    ]
    vk.vkGetPhysicalDeviceProperties.restype = None
    vk.vkDestroyInstance.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    vk.vkDestroyInstance.restype = None

    info = VkInstanceCreateInfo(sType=1)
    instance = ctypes.c_void_p()
    if vk.vkCreateInstance(ctypes.byref(info), None, ctypes.byref(instance)) != 0:
        return 3
    try:
        count = ctypes.c_uint32(0)
        if vk.vkEnumeratePhysicalDevices(instance, ctypes.byref(count), None) != 0:
            return 4
        if count.value == 0:
            return 5
        if count.value > MAX_PHYSICAL_DEVICES:
            sys.stderr.write(
                f"ICD exposes {count.value} devices (limit {MAX_PHYSICAL_DEVICES})\n"
            )
            return 6
        devices = (ctypes.c_void_p * count.value)()
        if vk.vkEnumeratePhysicalDevices(instance, ctypes.byref(count), devices) != 0:
            return 7
        for idx in range(count.value):
            props = VkPhysicalDeviceProperties()
            vk.vkGetPhysicalDeviceProperties(devices[idx], ctypes.byref(props))
            sys.stdout.write(f"{props.vendorID:04x}:{props.deviceID:04x}\n")
        return 0
    finally:
        vk.vkDestroyInstance(instance, None)


def pick_render_node(explicit_node):
    if explicit_node:
        return explicit_node
    drm_root = Path("/sys/class/drm")
    if not drm_root.is_dir():
        fail(
            "cannot inspect /sys/class/drm to choose a render node; "
            "set QEMU_RENDER_NODE or QEMU_VK_DRIVER_FILES"
        )
    cards = sorted(drm_root.glob("card[0-9]*"))
    if len(cards) > MAX_DRM_NODES:
        fail(
            f"more than {MAX_DRM_NODES} DRM cards under /sys/class/drm; "
            "set QEMU_RENDER_NODE and QEMU_VK_DRIVER_FILES explicitly"
        )
    for card in cards:
        boot_vga = card / "device" / "boot_vga"
        try:
            if boot_vga.exists() and boot_vga.read_text().strip() == "1":
                nodes = sorted((card / "device" / "drm").glob("renderD*"))
                if nodes:
                    return "/dev/dri/" + nodes[0].name
        except OSError:
            continue
    renders = sorted(drm_root.glob("renderD*"))
    if len(renders) > MAX_DRM_NODES:
        fail(
            f"more than {MAX_DRM_NODES} render nodes under /sys/class/drm; "
            "set QEMU_RENDER_NODE and QEMU_VK_DRIVER_FILES explicitly"
        )
    for node in renders:
        if (node / "device" / "vendor").exists() and (node / "device" / "device").exists():
            return "/dev/dri/" + node.name
    fail(
        "no DRM render node found under /sys/class/drm; "
        "set QEMU_RENDER_NODE or QEMU_VK_DRIVER_FILES"
    )


def read_pci_pair(render_node):
    try:
        resolved_name = Path(render_node).resolve().name
    except OSError:
        resolved_name = Path(render_node).name
    dev_dir = Path("/sys/class/drm") / resolved_name / "device"
    try:
        vid = int((dev_dir / "vendor").read_text().strip(), 16)
        did = int((dev_dir / "device").read_text().strip(), 16)
    except (OSError, ValueError):
        fail(
            f"cannot read PCI vendor/device IDs for render node {render_node}; "
            "set QEMU_VK_DRIVER_FILES explicitly"
        )
    return f"{vid:04x}:{did:04x}"


def collect_icd_dirs():
    raw_dirs = []
    for env_var in ("XDG_CONFIG_DIRS", "XDG_DATA_DIRS"):
        val = os.environ.get(env_var, "")
        for part in val.split(":"):
            part = part.strip()
            if part:
                raw_dirs.append(Path(part) / "vulkan" / "icd.d")
    for path_str in STANDARD_ICD_DIRS:
        raw_dirs.append(Path(path_str))
    seen = set()
    result = []
    for directory in raw_dirs:
        if not directory.is_dir():
            continue
        try:
            key = str(directory.resolve())
        except OSError:
            continue
        if key in seen:
            continue
        seen.add(key)
        result.append(directory)
        if len(result) >= MAX_ICD_DIRS:
            break
    assert len(result) <= MAX_ICD_DIRS
    return result


def collect_icd_files():
    seen = set()
    files = []
    for directory in collect_icd_dirs():
        for entry in sorted(directory.glob("*.json")):
            if not entry.is_file():
                continue
            try:
                key = str(entry.resolve())
            except OSError:
                continue
            if key in seen:
                continue
            seen.add(key)
            files.append(entry)
            if len(files) > MAX_ICD_FILES:
                fail(
                    f"more than {MAX_ICD_FILES} Vulkan ICD files found on host; "
                    "set QEMU_VK_DRIVER_FILES explicitly"
                )
    assert len(files) <= MAX_ICD_FILES
    return files


def derive_single_icd(render_node):
    target_pair = read_pci_pair(render_node)
    icd_files = collect_icd_files()
    if not icd_files:
        fail(
            "no Vulkan ICD files found in standard host directories; "
            "set QEMU_VK_DRIVER_FILES explicitly"
        )
    script_path = str(Path(__file__).resolve())
    timed_out = 0
    matched_icd = None
    matched_count = 0
    for icd_path in icd_files:
        probe_env = dict(os.environ)
        probe_env["VK_DRIVER_FILES"] = str(icd_path)
        probe_env.pop("VK_ICD_FILENAMES", None)
        probe_env.pop("VK_ADD_DRIVER_FILES", None)
        probe_env.pop("VK_LOADER_DRIVERS_SELECT", None)
        probe_env.pop("MESA_VK_DEVICE_SELECT", None)
        try:
            result = subprocess.run(
                [sys.executable, "-I", script_path, "--probe-icd", str(icd_path)],
                env=probe_env,
                capture_output=True,
                text=True,
                timeout=PROBE_TIMEOUT_SECONDS,
            )
        except subprocess.TimeoutExpired:
            timed_out += 1
            continue
        if result.returncode != 0:
            continue
        pairs = [line.strip().lower() for line in result.stdout.splitlines() if line.strip()]
        if target_pair in pairs:
            matched_icd = str(icd_path)
            matched_count = len(pairs)
            break
    if matched_icd is None:
        detail = f" ({timed_out} ICD probe(s) timed out after {PROBE_TIMEOUT_SECONDS}s)" if timed_out else ""
        fail(
            f"no host Vulkan ICD matches render node {render_node}{detail}; "
            "set QEMU_VK_DRIVER_FILES explicitly (or QEMU_VK_DRIVER_FILES=all for GP13)"
        )
    if matched_count != 1:
        fail(
            f"matching Vulkan ICD for {render_node} exposes {matched_count} GPUs; "
            "single-GPU default requires 1 device; set QEMU_VK_DRIVER_FILES explicitly"
        )
    assert matched_count == 1
    return matched_icd


def inject_rendernode(cmd, display, render_node):
    if not render_node or not display or not display.startswith("egl-headless"):
        return cmd
    updated = list(cmd)
    for idx in range(len(updated) - 1):
        if updated[idx] == "-display" and updated[idx + 1].startswith("egl-headless"):
            if "rendernode=" not in updated[idx + 1]:
                updated[idx + 1] = f"{updated[idx + 1]},rendernode={render_node}"
            break
    return updated


def main():
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--probe-icd", default="")
    parser.add_argument("--render-node", default="")
    parser.add_argument("--vk-driver-files", default="")
    parser.add_argument("--display", default="")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()

    if args.probe_icd:
        sys.exit(probe_single_icd(args.probe_icd))

    cmd = list(args.command)
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]
    if not cmd:
        fail("missing QEMU command after '--'")

    vk_arg = args.vk_driver_files.strip()
    env = dict(os.environ)
    render_node = args.render_node.strip()

    if vk_arg == "all":
        env.pop("VK_DRIVER_FILES", None)
        env.pop("VK_ICD_FILENAMES", None)
        if not render_node and args.display.startswith("egl-headless"):
            render_node = pick_render_node("")
    elif vk_arg:
        env["VK_DRIVER_FILES"] = vk_arg
        env.pop("VK_ICD_FILENAMES", None)
        if not render_node and args.display.startswith("egl-headless"):
            render_node = pick_render_node("")
    else:
        render_node = pick_render_node(render_node)
        matched_icd = derive_single_icd(render_node)
        env["VK_DRIVER_FILES"] = matched_icd
        env.pop("VK_ICD_FILENAMES", None)
        env.pop("VK_ADD_DRIVER_FILES", None)
        env.pop("VK_LOADER_DRIVERS_SELECT", None)

    cmd = inject_rendernode(cmd, args.display.strip(), render_node)
    os.execvpe(cmd[0], cmd, env)


if __name__ == "__main__":
    main()
