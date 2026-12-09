# GUI

The graphical session of FerrionOS on `x86_64` is provided by `ferrion-wm`, a user-owned Wayland compositor started from the console login on virtual terminal 3.

- **`ferrion-wm`** is the Wayland compositor and window manager. It manages outputs, input handoff, and Wayland client windows as the logged-in user (`euid=1000`), not as root.
- **`login`** on virtual terminal 3 authenticates the user, opens the virtual terminal's input consumer descriptor, sets up `/var/run/user/<uid>` and `session.log`, sets `GSETTINGS_BACKEND=keyfile`, and hands off to `/usr/bin/ferrion-wm` as configured by `/etc/login-session.toml` and `/etc/ferrion-wm/session.kdl`. Exiting `ferrion-wm` (`Mod+Shift+E`) returns to the login prompt on virtual terminal 3 without auto-restarting.

A filesystem configuration enables this session from an init unit: `config/desktop-minimal.toml` writes `/usr/lib/init.d/30_ferrion_session.service`, which runs `getty 3` with `FERRION_LOGIN_SESSION=1` on the third virtual terminal.

## Programs

The `desktop` configuration currently installs these programs with a Wayland graphical interface:

- COSMIC Terminal (`cosmic-term`), a terminal emulator
- COSMIC Files (`cosmic-files`), a file manager
- COSMIC Editor (`cosmic-edit`), a text editor
- Loupe (`loupe`), an image viewer
- The graphical installer (`installer-gui`), which runs as the unprivileged user and delegates disk writes to `/usr/libexec/ferrion-install-helper` via `sudo -S`

Which desktop apps FerrionOS ships is not settled and may change. One consistent desktop is a goal ([Influences](./influences.md)).

[Windowing and Graphics](./graphics-windowing.md) describes the display drivers, the rendering and the libraries that programs can use.
