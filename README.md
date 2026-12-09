# JTLab Networks

A small native Wayland network-control panel, drawn with cairo + Pango.
It follows the JTLab / `jtspeedtest` visual language: near-black surfaces,
thin grey borders, a configurable accent (amber by default), and a calm,
low-contrast layout.

It is a Wayland client only. There is no GTK, Qt, X11, or web view.

## Features

- Two sidebar tabs: **Wi-Fi** and **Bluetooth**.
- Animated radio toggle in the header, plus per-tab off/empty states.
- Live Wi-Fi state (SSID, IP, signal, security) from NetworkManager.
- Click-to-connect Wi-Fi rows, with a password dialog for secured
  networks. The connect action runs asynchronously and reports failures
  in the dialog.
- Saved Wi-Fi profiles stay visible even when out of range, marked
  **CONNECTED BEFORE**, with per-row **DISCONNECT** and **FORGET**
  actions. Clicking a saved row activates the stored profile without
  asking for the password again.
- Live Bluetooth adapter and paired-device list from BlueZ, with
  **CONNECT**, **DISCONNECT**, **TRUST**, and **FORGET** actions. **PAIR** on
  a new device uses the same one-shot BlueZ calls as Blueman: `Pair`,
  `Properties.Set("Trusted", true)`, then `Connect`.
- Successful Pair, Trust, or Connect actions remember the device for automatic
  reconnect on later runs. **DISCONNECT** and **FORGET** remove that remembering.
- Blueman-style adapter picker: click the hero **ADAPTER** value or the
  bottom adapter card to switch between BlueZ adapters. Paired and nearby
  rows only show devices belonging to the selected adapter.
- Asynchronous Wi-Fi scanning through libnm: the window stays responsive
  while NetworkManager scans.
- Real radio toggles through libnm (Wi-Fi) and BlueZ's D-Bus API via
  GDBus (Bluetooth). Neither backend shells out to a CLI.
- Keyboard controls and a draggable header.
- Pointer-shape feedback on interactive controls via
  `wp_cursor_shape_manager_v1`.

## Requirements

Build dependencies:

- `cc`, `make`, `pkg-config`
- `wayland-client`
- `wayland-protocols` (for the XML protocol definitions)
- `wayland-scanner`
- `xkbcommon`
- `cairo`
- `pangocairo`
- `libnm` / NetworkManager development headers
- `glib-2.0` / `gio-2.0` development headers (for GDBus)

Runtime dependencies are optional:

- NetworkManager for Wi-Fi state and toggles (libnm talks to it over D-Bus)
- BlueZ on the system bus for Bluetooth state, devices, and toggles
  (accessed through GDBus; no `bluetoothctl` or `rfkill` processes)

Without NetworkManager or BlueZ the panel still renders, but the affected
tab will show its empty/off state. Neither backend shells out to a CLI:
Wi-Fi uses libnm directly and Bluetooth uses the BlueZ D-Bus API.

## Build and run

```sh
cd ~/jtnetworks
make
./jtnetworks
./jtnetworks '#748382'   # override the amber accent
./jtnetworks rainbow     # cycle the accent colours (or --rainbow)
```

The accent can be given as a positional `#RRGGBB` or `RRGGBB` value, or with
`--accent COLOR`. Quote the `#` in a shell. Without an accent argument the
original amber `#E8A03C` is used. The hover and pressed shades are derived from
the chosen color automatically.

The accent can also be changed while the window is running:

```sh
jtnetworksctl accent '#748382'
jtnetworksctl '#748382'      # shorthand
jtnetworksctl rainbow        # toggle colour cycling
jtnetworksctl rainbow on     # or: off / toggle
jtnetworksctl fonts          # re-read /etc/jt/fonts.conf
jtnetworksctl quit
```

`rainbow` cycles through the hue wheel every eight seconds. Turning it off
restores the accent that was in use before; setting an explicit accent stops
the cycling and becomes the new base colour.

JTLab uses this control socket to update the accent live when the wallpaper
changes, so a running network panel does not need to restart.

Install the binary and hicolor icon into `/usr/local`:

```sh
sudo make install
```

That installs:

- `/usr/local/bin/jtnetworks`
- `/usr/local/bin/jtnetworksctl`
- `/usr/local/share/icons/hicolor/scalable/apps/jtnetworks.svg`
- `/usr/local/share/icons/hicolor/256x256/apps/jtnetworks.png`

Uninstall with `sudo make uninstall`. Use `make install PREFIX=/usr` for a
distribution-style prefix, or set `DESTDIR` when packaging.

The client requests an `xdg-toplevel-icon-v1` icon when the compositor
supports it, and also uses the app ID `jtnetworks`. Installing the hicolor
icon gives taskbars and launchers a theme lookup fallback.

## Controls

| Input | Action |
| --- | --- |
| Click a Wi-Fi row | Open the connect dialog, or activate a saved profile |
| Click a Bluetooth row | Connect a paired device |
| Click the `ADAPTER` value or adapter card | Open the Bluetooth adapter picker |
| Row `DISCONNECT` / `TRUST` / `FORGET` | Disconnect, trust, or remove the saved network/device |
| Type / `Backspace` | Edit the password while the dialog is open |
| `Up` / `Down` in the adapter picker | Highlight another adapter |
| `Enter` | Confirm a pairing popup / connect dialog, select an adapter in the picker, otherwise toggle the active radio |
| `Esc` | Close the adapter picker or cancel a pairing popup / dialog, otherwise quit |
| `Tab`, `Left`, `Right`, `h`, `l` | Switch tab |
| `1` / `2` | Jump to Wi-Fi / Bluetooth |
| `Space` | Toggle the active radio |
| `S` | Scan for Wi-Fi networks / start or stop Bluetooth device discovery |
| `q` | Quit |
| Drag the header | Move the window |

Click the sidebar entries to switch tabs, the header toggle to change the
active radio, the section action (`SCAN` / `PAIR NEW`), a row to connect,
the row buttons to disconnect or forget, or the `TURN ON` button in an
off state.

A pairing popup is answered with its button or `Enter`; `Esc` or **CANCEL**
rejects it. Clicking outside the small popup does not cancel pairing, and
finishing a Bluetooth operation does not dismiss a still-pending confirmation
or PIN request. Display-only code popups close automatically when BlueZ
reports the device paired or disconnected, as Blueman does.

For a secured network, the dialog starts with an empty password field.
Enter the password and press `Enter` or click `CONNECT`. Networks that
NetworkManager remembers remain listed as saved after a restart, even if
they are currently out of range. Clicking one activates its stored profile
without asking for the password again; **FORGET** deletes that profile.

Paired Bluetooth devices can be connected or disconnected from the row.
Connected devices also show **TRUST**, which writes `Trusted=true` through
BlueZ; the row then shows `( trusted )`. **PAIR** on a discovered device calls
`Device1.Pair`, writes `Trusted=true` through D-Bus, and then calls
`Device1.Connect`. **FORGET** removes the pairing via
`Adapter1.RemoveDevice` on the device's own adapter.

A successful Pair, Trust, or Connect stores the device as auto-connect in the
same state file as the window geometry, keyed by the adapter address rather
than `hci0`/`hci1`. While the panel is running, it retries those remembered
devices about every 15 seconds and connects only devices BlueZ still reports as
paired, trusted, powered, and disconnected. On the first run, devices that were
already paired and trusted in BlueZ are added to that list automatically.
Clicking **DISCONNECT** or **FORGET** removes the device from that list. This is
a retry inside the panel; it does not add a background service or power on
adapters at boot.

Click the hero **ADAPTER** value or the bottom adapter card to open a picker
listing every BlueZ adapter, with its power/discovery state. Click an adapter
or use `Up`/`Down` and `Enter` to select it; `Esc` or a click outside the
picker closes it. Switching adapters stops discovery on the old adapter and
refreshes the visible rows, so paired and nearby devices always belong to the
selected adapter.

The `PAIR NEW` action starts real device discovery through BlueZ's
`org.bluez.Adapter1.StartDiscovery` method. Discovered unpaired devices
appear as **Nearby** rows with a **PAIR** button; each row calls
`org.bluez.Device1.Pair` on the object BlueZ published. BlueZ drives the
pairing conversation through an in-process `org.bluez.Agent1` implementation
registered at `/org/jtnetworks/BlueZAgent` — PIN entry, passkey entry, numeric
confirmation, and authorization prompts appear in a compact pairing popup.
The popup is raised even while a device is connecting or a Wi-Fi dialog is
open, so a request to pair is always visible and answerable. The agent is also
made the system default after registration, so pairing attempts initiated by
a remote device raise the same popup while this panel is running. Outgoing
Pair/Connect actions use this connection's own agent either way.
While scanning, the button reads **SCANNING**; scanning continues until that
button is clicked again or the app exits, and device actions do not stop it.
All Bluetooth operations use BlueZ D-Bus interfaces via GIO/GDBus; no CLI
helper processes are spawned.

## How the backend works

- Wi-Fi state comes from libnm. The list merges NetworkManager's Wi-Fi
  access points with saved Wi-Fi connections, matches them by SSID, and
  keeps saved profiles as rows even when they are out of range.
- Scans are requested with `nm_device_wifi_request_scan_async()`. The
  Wayland event loop also pumps the GLib main context, so libnm callbacks
  and D-Bus signals never block rendering.
- Connecting builds an `NMConnection` in memory and calls
  `nm_client_add_and_activate_connection_async()`. The dialog stays open
  with the error text if NetworkManager rejects the attempt.
- Saved-profile actions use libnm:
  `nm_client_activate_connection_async()`,
  `nm_client_deactivate_connection_async()`, and
  `nm_remote_connection_delete_async()`. The footer reports success or
  the NetworkManager error.
- NetworkManager signals refresh the visible state when an external
  client connects, disconnects, adds a profile, or toggles the radio.
- Idle ambient motion (dust, brand bars, orbit dots, hero pulse rings,
  and the scan radar) runs continuously at up to 30 fps. The static UI
  is rendered once into a cached surface; each frame blits that cache
  and redraws only the animated overlay. In testing this keeps idle
  cost around 10% of one core instead of repainting the whole window.
  Tab/radio transitions and changes to the static UI rebuild the cache.
- Bluetooth state and devices come from BlueZ's
  `org.freedesktop.DBus.ObjectManager.GetManagedObjects` on the system
  bus, read through GDBus. Every `Adapter1` object is enumerated for the
  picker; the selected adapter is remembered by object path across refreshes
  and mirrored into the fields used by the header and radio/scan actions.
  Devices are filtered to that adapter using `Device1.Adapter` (with the
  object path prefix as a fallback), and each row records its parent adapter
  so **FORGET** calls `Adapter1.RemoveDevice` on the right object. Rows
  include paired, bonded, and connected devices; devices that are only
  advertising appear as **Nearby** while discovery is active. Nearby rows
  offer **CONNECT** and **PAIR**, so a
  device that allows unpaired GATT connections can be used without bonding
  first. Paired rows show `( trusted )` beside the device details when BlueZ
  reports `Trusted=true`. BlueZ sometimes reports one physical device through
  more than one object path; entries are collapsed by MAC address, preferring
  the paired/bonded/connected row. Device actions call `Device1.Connect`,
  `Device1.Disconnect`, `Device1.Pair`, `Properties.Set("Trusted", true)` for
  the connected-row **TRUST** button, or `Adapter1.RemoveDevice` asynchronously
  on the object BlueZ already published, as Blueman does. The
  panel does not stop discovery and does not call the experimental
  `Adapter1.ConnectDevice` before a device action. A new-device **PAIR** folds
  Blueman's separate Pair/Trust/Connect steps into one chain:
  `Device1.Pair`, `Properties.Set("Trusted", true)`, then `Device1.Connect`.
  The Nearby row is held briefly because BlueZ may replace the advertising
  object with the connected one; the row is dropped as soon as a real row for
  the same MAC appears. The `org.bluez.Agent1` implementation registers with
  `KeyboardDisplay`, so BlueZ selects this connection's agent for `Pair`/
  `Connect` started here. After registration it also requests default-agent
  status, like Blueman, so incoming requests from remote devices are routed
  here too; the role is re-asserted immediately before each Pair/Connect in
  case another UI took it and changed the adapter IO capability. If Agent1
  registration fails, the footer warns that prompts are disabled. A failed
  default-agent request is logged but does not break outgoing pairs.
  `DisplayPinCode`/`DisplayPasskey` reply immediately as
  Blueman does and their popups close when the device becomes paired or
  disconnects, but no `Canceled` reply is sent for these notifications. Their
  wording tells the user to type the shown code on the keyboard itself and
  press Enter there; clicking **DONE** only dismisses the panel's popup.
  Canceled D-Bus errors are not shown as connection failures, matching
  Blueman's connection error handling. No helper processes are
  spawned. The panel does not manage BlueZ's connection lifecycle beyond that
  explicit PAIR sequence: it sends the user's request, then follows BlueZ's
  property/object signals for the resulting state. There is no custom busy
  retry, ConnectDevice handoff, or services polling. Connect uses a
  60-second timeout and pairing a 120-second timeout. Relevant BlueZ
  property/object signals are coalesced into one refresh, so a burst of LE
  advertisement data does not repeatedly block the Wayland loop.
- `PAIR NEW` calls `Adapter1.StartDiscovery` / `StopDiscovery` and shows
  discovered unpaired devices as **Nearby** rows. An in-process
  `org.bluez.Agent1` answers BlueZ's PIN, passkey, confirmation, and
  authorization requests through the compact pairing popup, including
  requests raised while `Device1.Connect` is in flight and requests initiated
  by remote devices. `AuthorizeService` offers **ALWAYS**, which sets
  `Trusted=true` before answering like Blueman's "Always accept". **CANCEL**
  or `Esc` replies `Rejected` for PIN/passkey/service prompts and `Canceled`
  for confirmation/authorization prompts; a second simultaneous request is
  also `Canceled`.
- The Wi-Fi radio toggle uses the NetworkManager D-Bus property through
  libnm; the Bluetooth toggle sets `Adapter1.Powered` over D-Bus.
- After an action or toggle the panel re-reads the real state shortly
  afterwards.
- The Wi-Fi list is sorted with the connected network first, then saved
  profiles, then by signal strength.

## Layout and palette

- Window: 880 x 600 logical pixels, fixed size.
- App ID: `jtnetworks`; title: `JTLab Networks`.
- Font family: Liberation.
- Palette: background `#030303`, foreground `#FFFFFF`, border `#404040`,
  default accent `#E8A03C` (overridable at launch), success `#66B366`.
- Decoration: client-side, with a rounded outer surface.

The source is intentionally contained in `jtnetworks.c`. Protocol
bindings are generated by `wayland-scanner` through the Makefile.
