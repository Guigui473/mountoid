# libmtp (bundled)

Source of [libmtp](https://github.com/libmtp/libmtp) 1.1.23 (upstream commit in
`UPSTREAM_COMMIT`), licensed under the GNU LGPL 2.1 or later (`COPYING`).

Mountoid compiles it into `mountoid-fs` instead of linking the system library
because libmtp does not export the PTP call Mountoid needs to list a whole
folder in one request (`ptp_mtp_getobjectproplist_generic` with depth 1):
with one request per file, Android opens every photo to read its EXIF data
and a camera folder of several thousand pictures takes minutes to appear.

Files are copies of upstream, except:

- `config.h`, `gphoto2-endian.h`: hand-written replacements for the files
  libmtp's `configure` generates (portable to macOS and Linux);
- `libmtp.h`, `_stdint.h`: generated from upstream templates;
- `libusb1-glue.c`, modified by Mountoid (search for "Mountoid"):
  - when OpenSession gets no answer, the phone is given time (busy with a
    request of a previous client such as macOS' Image Capture, or still
    starting its MTP service): what it sends is read and thrown away, and
    OpenSession is asked again, for up to `libmtp_mountoid_patience_ms`;
    an answer meant for the previous client is thrown away the same way.
    Only then does libmtp fall back to `libusb_reset_device()`, which the
    program can forbid (`libmtp_mountoid_no_usb_reset`): on macOS a USB
    reset re-enumerates the phone (new address, dead handle) and lets
    Image Capture grab it again. No PTP class control requests are sent
    (recent Android versions handle them in their MTP service, and block
    their control pipe if it is busy);
  - `libmtp_mountoid_unstick_first`: read stale data before the first
    OpenSession;
  - after a USB reset, the old handle is closed without sending anything
    on it (it may belong to a device that no longer exists).
- `libmtp.c`, modified by Mountoid: after the Android/Aricent/Sony
  detection adds its default bug flags, the flags in the global
  `libmtp_mountoid_clear_flags` are removed again (Mountoid removes
  `FORCE_RESET_ON_CLOSE` on macOS: the reset re-enumerates the phone, which
  then looks unplugged and plugged in again right after an eject).

To update: copy the same files from a newer libmtp `src/` directory, then
apply the `libusb1-glue.c` and `libmtp.c` changes above again.
