# lok 🐵

**m**onkey **lock**er (or matteo's locker, pick your favorite) — a simple
screen locker for X, in the spirit of [slock](https://tools.suckless.org/slock/)
but with proper text rendering and a three-wise-monkeys state machine.

| idle | typing | wrong password | caps lock |
|------|--------|----------------|-----------|
| ![init](screenshots/1-init.png) | ![typing](screenshots/2-typing.png) | ![failed](screenshots/3-failed.png) | ![caps](screenshots/4-caps.png) |

## Features

- 🐵 idle / 🙈 typing (it's not looking, promise) / 🙊 wrong password /
  🙉 caps lock warning — all emojis configurable per state
- background color per state; the typing state alternates between two
  colors on every keypress, slock style; this typing feedback can be
  disabled
- configurable title, subtitle and footer text, rendered with pango;
  any of them can be disabled
- every text field (title, subtitle, footer) supports live
  `strftime(3)` expansion — any of them can act as a clock;
  controlled per-field via the `-T`/`-S`/`-B` flags or the `[datetime]`
  settings in `config.ini`
- asynchronous fingerprint unlocking through a dedicated fprintd PAM service
- failed attempt counter
- multi-monitor aware: the text stack is centered on each extended monitor
  and in the shared area of mirrored outputs (XRandR). Every X screen gets
  its own lock window.
- scales the lock screen to the X11 session's `Xft.dpi` setting, including
  changes made while the screen is locked
- wrong-password feedback via color, emoji and counter; optional
  `fail_on_clear` like slock
- optional DPMS timeout to turn the monitor off while locked
- the whole process is locked in RAM (`mlockall(2)`), so the typed
  password can never end up in swap
- OOM-killer protection on Linux
- runs a command after locking, e.g. `lok systemctl suspend`

## Requirements

libx11, libxext, libxrandr, pango (pangocairo), PAM development headers/library and a color emoji font.
Fingerprint unlocking also requires fprintd.
On Arch:

```sh
sudo pacman -S --needed base-devel pkgconf libx11 libxext libxrandr pango cairo glib2 pam fprintd noto-fonts-emoji
```

## Installation

### Prebuilt release

GitHub Releases provides a statically linked `lok` for Linux x86-64 and ARM64.
Run it in an X11 session with local user accounts, Fontconfig and a color emoji font.
Fingerprint unlocking also requires glibc, Linux-PAM and fprintd on the host
for the bundled PAM helper.

Install the latest release.

```sh
curl -fsSL https://raw.githubusercontent.com/mattmezza/lok/main/install.sh | sudo sh -s -- install
```

Upgrade an existing installation.

```sh
curl -fsSL https://raw.githubusercontent.com/mattmezza/lok/main/install.sh | sudo sh -s -- upgrade
```

Append a tag such as `v0.1.0` to either command to choose a specific release.
The installer verifies the release archive's SHA-256 checksum before installing
the setuid locker to `/usr/local/bin/lok`. Run `lok -v` to check the installed
version. Run `lok` as your normal user to lock your session.

Uninstall the locker, PAM helper and manual page.

```sh
curl -fsSL https://raw.githubusercontent.com/mattmezza/lok/main/install.sh | sudo sh -s -- uninstall
```

The installer creates `/etc/pam.d/lok-fingerprint` when it is missing. Existing
PAM policy is preserved during install, upgrade and uninstall.

### Build from source

```sh
make
sudo make install
sudo make install-pam
```

This installs `lok` setuid root (needed to read `/etc/shadow`; privileges
are dropped to `nobody` in the UI process before rendering and screen grabs).
A separate PAM supervisor retains the original privilege, captures the real
invoking user's name before the drop, and is forked before reading the password
hash or opening X. Run `lok` as your normal user, **not `sudo lok`**, which would
authenticate root.

`install-pam` explicitly installs `/etc/pam.d/lok-fingerprint` as root-owned mode
0644. It is separate from `install` to avoid replacing a locally customized PAM
policy during routine upgrades. The supplied fingerprint-only policy is:

```pam
auth required pam_fprintd.so max-tries=3 timeout=30
```

Do not include `system-auth` or add `pam_permit` to this service. Only fingerprint
success should satisfy this policy. Missing, symlinked, non-root-owned or
writable-by-group/others service files disable fingerprint authentication;
password unlocking still works. Set `enabled = false` under `[fingerprint]`
in `config.ini`, or remove this service file to disable fingerprint
unlocking (uninstall leaves administrator-managed PAM policy in place).

A circular fingerprint indicator appears below the subtitle when fingerprint
unlocking is enabled. Set `show_icon = false` under `[fingerprint]` to hide it
and skip D-Bus monitoring while keeping fingerprint unlocking enabled. The
icon is muted while waiting and bright while fprintd reports
finger contact. Failed scans display a red cross for three seconds, then return
to waiting as authentication retries. If the worker becomes unavailable, the
cross remains visible; password input stays available. Contact feedback depends
on the device driver reporting fprintd's `finger-present` property. The Broadcom
CV3+ TOD driver 6.4.062.0 did not emit contact changes in a live verification
test (retry and match results were emitted), so it cannot currently provide
touch-triggered brightness. Contact pulses from supporting drivers remain
visible for at least 250 ms. D-Bus events
are advisory only: only the isolated PAM worker can authorize an unlock.

Scanning begins only after all screens lock. Either enrolled index finger can
unlock; password input and Return remain usable during scanning. Failed scans,
missing hardware and PAM errors retry automatically after three seconds. The PAM
policy times out after 30 seconds; a supervisor also kills stalled attempts after
40 seconds and retries. Successful authentication and exiting lok cancel the
worker and close its fprintd connection, releasing the reader.

To test on your laptop, first confirm `fprintd-verify "$USER"`, then run `lok`
from a terminal in your X11 session. Try each enrolled index finger in separate
locks, an unenrolled finger, and waiting through a timeout before retrying. Also
type and submit your password while the reader is scanning. Confirm the reader
is released afterward with another `fprintd-verify "$USER"`. To test the fallback,
move `/etc/pam.d/lok-fingerprint` aside before launching lok, unlock with your
password, then restore it. Keep a second session available during initial testing.

## Configuration

lok reads `$XDG_CONFIG_HOME/lok/config.ini` at startup. With an unset, empty
or relative `XDG_CONFIG_HOME`, it reads `~/.config/lok/config.ini`.
The [example config](config.ini) lists every setting and its built-in default.
Copy it from the repository or release archive, then edit it as your normal user.

```sh
config_dir="${XDG_CONFIG_HOME:-$HOME/.config}"
case "$config_dir" in /*) ;; *) config_dir="$HOME/.config" ;; esac
mkdir -p "$config_dir/lok"
cp -n config.ini "$config_dir/lok/config.ini"
```

You can keep just the settings you want to override. lok uses built-in defaults
for missing or invalid settings. Changes take effect the next time lok starts.
To migrate an older `config.h`, copy your custom values into the matching INI
settings. The locker drops privileges to `nobody` and its primary group.

The `[text]` setting `fingerprint_subtitle` applies when fingerprint unlocking
is enabled. Otherwise lok uses `subtitle`. The `-s` flag overrides either one.

lok scales the text, emoji, fingerprint indicator, glow and spacing together
using the session's `Xft.dpi` X resource. The default is 96 DPI when the resource
is missing or invalid. For example, `Xft.dpi: 144` gives 150% scaling on every
monitor in the session.

The texts can also be overridden at runtime:

```
lok [-v] [-t title] [-s subtitle] [-b bottomtext] \
      [-T 0/1] [-S 0/1] [-B 0/1] [-A 0/1] [cmd [arg ...]]
```

An empty string disables an element: `lok -t "" -s "" -b ""` gives you a
bare colored screen with just the monkey.

The `-T`/`-S`/`-B` flags override the `[datetime]` settings for the title,
subtitle and footer. When enabled, `strftime(3)` specifiers such as `%H:%M` or `%A`
are replaced with the current time and updated every second.

The `-A` flag overrides `[appearance]` `typing_background_feedback`, which
defaults to `false`. Set it to `true` to alternate the background on each keypress.

Set `background_glow = true` under `[appearance]` for a soft glow behind the
centered content on each monitor. Set `background_glow_color` in the same section
to an X11 color name or a hex color such as `#d18aff`. It defaults to `#70a3f2`.
The effect is static and uses the normal redraw schedule.

```sh
# footer still acts as a clock; title and subtitle are static
lok -T 0 -S 0

# all three fields show the current time
lok -t "%A %H:%M" -s "%B %d" -b "locker since %H:%M:%S"

# title can be a clock too, footer is static
lok -t "It is %H:%M" -B 0

lok systemctl suspend
xss-lock -- lok &        # lock automatically on suspend/idle
```

## Testing

`make test` runs a headless end-to-end test (lock → wrong password →
caps lock → correct password → unlock) under Xvfb, using an `LD_PRELOAD`
shim to inject a known password hash and a deliberately blocked PAM worker,
so no root is needed and password responsiveness/worker cancellation are tested.
The test also checks that changing `Xft.dpi` resizes the live lock screen.
Fork/socket tests also cover fingerprint success, failure, refused prompts,
missing/unsafe PAM policy, timeouts, retries, cleanup and abrupt locker exit. Requires
`xorg-server-xvfb`, `xdotool` and `openssl`.

## Cutting a release

Push the release commit and authenticate the GitHub CLI with `gh auth login`.

```sh
make release name=v0.1.0
```

The target tags the current commit, creates a draft GitHub Release and starts
Actions for that tag. Actions verifies both static binaries, uploads the
archives and checksums, and publishes the draft. A failed run leaves the draft
in place for a retry.

Binary archives include third-party license notices. The release's library
source archives and tagged source tree provide the materials to rebuild and
relink `lok` using `.github/static.Dockerfile` and `make lok-static`.

## Security notes

Fingerprint authentication adds a small privileged supervisor and PAM child.
The UI receives a single success byte on an unnamed socketpair; there is no
public socket, PID-based signal unlock, environment-selected identity or PAM
service, and no password sent to PAM. Only the supervisor can send success, after
its child exits normally with successful `pam_authenticate` and `pam_end`.
PAM prompts are rejected. The PAM child closes the UI socket, and the post-lock
command closes it before exec. EOF on UI death cancels/reaps the PAM child;
normal unlock waits for cleanup before destroying lock windows. The supervisor uses root in all UID slots on setuid launches and disables
core dumps to prevent caller signals or inspection. It
processes only a start byte and cancellation; it never parses user-supplied
commands. Root-owned PAM configuration and its modules remain trusted code.
The shipped policy authenticates fingerprints only; it does not add PAM account
or session management to lok's existing password policy.

The usual X11 locker caveats apply: lok grabs the keyboard and pointer
and disables the OOM killer for itself, but it cannot stop someone from
switching to another VT (disable that in your Xorg config if you care) or
from sysrq-killing the X server. It protects against the casual passerby,
not against a forensics lab.

## License

MIT/X Consortium License, see [LICENSE](LICENSE). Derived from slock by
the suckless.org community.
