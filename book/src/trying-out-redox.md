# Trying Out FerrionOS

There are several programs and tools to try on FerrionOS. Some are installed in the default `desktop` image (`config/x86_64/desktop.toml`), and others can be added to a custom configuration by package name; [Including Programs in FerrionOS](./including-programs.md) describes how to add a package to an image.

FerrionOS publishes no images, so build the `desktop` image yourself with `CI=1 COOKBOOK_LOGS=true make all` ([Building FerrionOS](./podman-build.md)). To try optional packages such as `git` or `rustpython`, add them to a custom configuration that includes `desktop.toml`.

The system has no Wi-Fi driver, so if you need Internet access for some of the things you want to do, use an Ethernet cable or [run FerrionOS in a virtual machine](./running-vm.md). Most of the suggestions below do not require Internet access.

Many of the available commands are in the folder `/usr/bin`, which is included in your command path. Open a Terminal window and type `ls /usr/bin` (or `ls /scheme/file/usr/bin`) to see some of the available commands.

## Programs

### FFmpeg

The `desktop` image includes the allow-listed `ffmpeg` package (`ffmpeg` and `ffprobe`, built without `ffplay`).

- Run the following command to inspect a media file:

```sh
ffprobe clip.mkv
```

- Run the following command to decode an audio or video file:

```sh
ffmpeg -i clip.mkv -f null -
```

### COSMIC Files

A file manager written in Rust, similar to GNOME Nautilus or Files. The `desktop` config currently installs it, so the default image has it as well. Which desktop apps FerrionOS ships is not settled and may change.

### COSMIC Editor

A text editor written in Rust, similar to KDE KWrite. The `desktop` config currently installs it as well.

### Git

Git is a tool used for source code management.

- Run the following command to download a Git repository:

```sh
git clone repository-link
```

(Replace the "repository-link" part with your repository URL)

### RustPython

RustPython is a Python 3.11+ interpreter written in Rust.

- Run the following command to run your Python script:

```sh
rustpython script-name.py
```

(Upstream states that the [PyPI](https://pypi.org/) dependency manager is supported)

### Kibi

Kibi is the default terminal text editor inspired on GNU Nano but with more features, run the `kibi` command to use it.
