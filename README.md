# Chrome Kiosk for Intel iMac

A small Debian 13 live system that boots straight into full-screen Google Chrome.
It runs from a USB stick. There is no desktop, no installer and no other apps.

The ISO boots on 64-bit Intel Macs (UEFI) and on standard BIOS PCs.

## Files

- `dist/chromekiosk-amd64.iso` — the image to flash to a USB stick. Build it with `build.sh`; it is not stored in this git repository because it is larger than 1 GB.
- `dist/SHA256SUMS` — SHA-256 checksum of the last built ISO.
- `auto/`, `config/`, `build.sh` — source files to rebuild the image.
- `web/kiosk-web.c` — source of the local web dashboard. The build compiles it with `gcc` inside the image.

## 1. Flash the ISO to a USB stick

Use a USB stick of 8 GB or more. Everything on the stick is erased.

**macOS**

```sh
diskutil list
diskutil unmountDisk /dev/diskN          # replace N with the USB disk number
sudo dd if=dist/chromekiosk-amd64.iso of=/dev/rdiskN bs=4m
diskutil eject /dev/diskN
```

**Linux**

```sh
lsblk                                    # find the USB device, for example /dev/sdX
sudo dd if=dist/chromekiosk-amd64.iso of=/dev/sdX bs=4M status=progress conv=fsync
sync
```

**Windows**

Use Rufus. Select the ISO and write it in **DD mode** when Rufus asks.

Do not use a tool that only copies files to a FAT32 stick. The ISO must be written sector by sector.

## 2. Boot the iMac

1. Keep the USB stick connected.
2. Turn on the iMac and hold **Option (Alt)** until the boot picker appears.
3. Choose **EFI Boot** and press Return.

The first start takes longer than later starts. Chrome opens on `https://www.google.com/` in kiosk mode.

iMacs with an Apple T2 chip: turn off Secure Boot first. Start macOS Recovery, open **Startup Security Utility**, set **Secure Boot** to **No Security**, and allow booting from external media. The setting is under **Security Policy** in newer versions of the utility.

Very early Intel iMacs from 2006 and 2007 use 32-bit UEFI. This image is 64-bit only and will not boot on them.

The USB stick must stay connected while the iMac runs.

## 3. First start and saved data

On the first start, the kiosk uses free space at the end of the USB stick to make a storage partition. Chrome bookmarks, saved website passwords, logins, cookies, downloads and Wi-Fi connections are saved there. You do not need to reboot after this step.

In Chrome, press **Ctrl+D** to save a bookmark. When you log in to a website, Chrome asks **Save password?** — press Tab until **Save** is selected and press Return. Both stay after a restart.

Changes made during the first start, such as a new admin password, are copied to the storage partition when the iMac shuts down or restarts in the normal way. Do not pull the power or the USB stick on the first start.

This needs at least 1 GB of free space after the ISO. A stick of 8 GB or more is recommended. If the stick has no free space, the kiosk still works, but it forgets everything at shutdown.

Your existing Chrome profile is not imported. Log in to websites again in the kiosk browser.

Re-flashing the stick erases the saved data. The storage partition is only created on USB sticks; it is not created on a CD/DVD or on an internal disk.

## 4. Basic settings

| Setting | Value |
| --- | --- |
| Hostname | `chrome-kiosk` |
| Kiosk user | `kiosk` |
| User password | `kiosk` |
| Administrator | `admin` |
| Admin password | `iMac-Admin-2026` (change it) |
| Auto-login | On, no password prompt |
| Start page | `https://www.google.com/` |
| Keyboard | US English |
| Language | English (US), UTF-8 |
| Time zone | UTC |
| Network | Ethernet automatic; Wi-Fi through `nmtui` |
| Screen blanking | Off |
| Sound | PipeWire |
| Local web dashboard | `http://127.0.0.1:8080/` (admin password required) |

### Connect to Wi-Fi

Chrome is full-screen and has no address bar. Wi-Fi setup uses a text screen on another virtual terminal.

1. Press **Ctrl+Alt+F2**. On an Apple keyboard with media keys, use **Fn+Ctrl+Alt+F2**.
2. The kiosk login is automatic. You are already at a `kiosk@chrome-kiosk` prompt.
3. Run:

   ```sh
   sudo nmtui
   ```

4. Select **Activate a connection**, select your Wi-Fi network, enter the password, and press Return.
5. Press **Ctrl+Alt+F7** to return to Chrome.

Ethernet works without setup. If Wi-Fi does not appear, use a wired connection or a USB Ethernet adapter. Very old Broadcom Wi-Fi chips can need firmware that Debian does not ship.

### Restart or shut down

From the setup terminal (Ctrl+Alt+F2):

```sh
sudo reboot
sudo poweroff
```

**Ctrl+Alt+Delete** also restarts the iMac.

### Administrator access

The `kiosk` login is for everyday use and cannot get full root access. Use the separate `admin` account to repair the system.

1. Press **Ctrl+Alt+F2**. On an Apple keyboard with media keys, use **Fn+Ctrl+Alt+F2**.
2. At the `kiosk@chrome-kiosk` prompt, run:

   ```sh
   su - admin
   ```

3. Type the admin password `iMac-Admin-2026` and press Return. The prompt changes to `admin@chrome-kiosk`.
4. Run `sudo -i` to open a root shell. Type the admin password again if asked. The prompt changes to `root@chrome-kiosk`.
5. Run your commands in the root shell. Type `exit` to leave it, then `exit` again to leave the admin shell. Press **Ctrl+Alt+F7** to return to Chrome.

To run one command as root, put `sudo` before it, for example:

```sh
sudo apt update
```

The `kiosk` account cannot read the admin password file or use full `sudo`.

The default admin password is written in this README and in `config/includes.chroot/etc/kiosk-admin.conf`. Change it before you give the computer to another person:

1. Press **Ctrl+Alt+F2**, run `su - admin`, and type the current admin password.
2. Run `passwd`. Type the current password, then the new password twice.

The new password is saved on the USB stick when the iMac restarts or shuts down in the normal way. If the stick has no storage partition, the admin password returns to the default at each start. If you forget the password, edit `kiosk-admin.conf` and rebuild the ISO.

### Web dashboard (in Chrome)

The kiosk runs a small local web dashboard at `http://127.0.0.1:8080/`.
It listens on `127.0.0.1` only, so other computers cannot open it.

1. In Chrome, press **Ctrl+L** and type `http://127.0.0.1:8080/`, then press Return.
2. Type the admin password and press **Log in**.
3. Use the buttons on the page. The page shows the result and refreshes while a job runs.

The web page has the same six options as the text dashboard: set the startup website (with a check box to restart Chrome), save all changes now, change the admin password, create a new ISO, write an ISO to a USB stick, and show status and storage.

For "Create new ISO" and "Write ISO to USB stick", first mount the network drive or check the USB disk name on the text dashboard or in a terminal. To mount a network share, see the example below.

The login uses the admin password. After 30 minutes without activity the page asks for the password again. Wrong passwords wait about one second before the page answers again.

### Setup dashboard (text screen)

On the iMac, a text dashboard lets you change settings and make a new ISO.

1. Press **Ctrl+Alt+F2**.
2. Run `su - admin` and type the admin password.
3. Run `sudo kiosk-dashboard` and type the admin password again.

The text dashboard has these choices:

1. **Set the startup website.** Type the address, for example `https://example.com/`. The setting is saved on the USB stick and Chrome opens it after a restart.
2. **Save all changes now.** Copies all changes to the USB storage partition right away. The system also does this at a normal restart or shutdown.
3. **Change the admin password.** Changes the `admin` password and saves it for new ISOs too.
4. **Create a new ISO with these settings.** Makes a new ISO with the current startup website and admin password built in. It takes 10 to 15 minutes and needs about 4 GB free on the USB stick. Type the folder for the ISO: a mounted network drive, an external USB drive, or a folder on the stick. The new ISO is `chromekiosk-amd64.iso`. Chrome bookmarks and saved passwords are not in the ISO; they stay on each USB stick.
5. **Write an ISO file to a USB stick.** Writes an ISO file to a second USB stick and erases that stick. It cannot write to the stick the iMac is running from.

To save the new ISO to a network drive, mount the share first in another terminal (Ctrl+Alt+F3), for example:

```sh
sudo mkdir -p /mnt/share
sudo mount -t cifs //server/share /mnt/share -o username=user
```

Then use `/mnt/share` as the folder in the dashboard. Copy the ISO to the USB stick on another computer, or use choice 5 with a second USB stick.

## 5. Change the start page

To change the default start page in new ISOs, edit `config/includes.chroot/etc/kiosk.conf`:

```sh
START_URL="https://example.com/"
```

Then rebuild the ISO with the steps below. Put the URL in quotes and end it with a slash.

The kiosk profile is stored at `/home/kiosk/.config/google-chrome-kiosk`.

## 6. Rebuild the ISO

The build runs on Debian 13 (trixie) as root. It downloads Debian packages and the current Google Chrome `.deb`.

```sh
sudo ./build.sh
```

The build compiles `web/kiosk-web.c` inside the image. The result is written to `dist/chromekiosk-amd64.iso` and `dist/SHA256SUMS`.

The build needs network access. It uses `live-build` and the Trixie archives `main`, `contrib`, `non-free` and `non-free-firmware`.

## Limits

- This is a live USB system. It does not install to the internal disk and does not touch macOS.
- Google Chrome is proprietary software and comes from Google's download server.
- Chrome does not update itself inside the image. Rebuild the ISO to get a newer Chrome.
- One Chrome profile is used. Website logins stay until the user logs out or the stick is re-flashed.
- There is no printer setup, Bluetooth setup, file manager or office software.
- Only 64-bit UEFI (most Intel iMacs from 2008 onward) and BIOS are supported.
