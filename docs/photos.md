# Photos and the background

Two optional looks, both off until you turn them on in the [screen editor](editor.md): a **photo frame** in the
idle tour, and a faint **background texture** behind the cards. Words like *the server* are explained in the
[index](README.md#words-used-in-these-pages).

![A photo shown full screen with the clock in the corner](screenshots/photo.png)

## Photo mode

When the panel is left alone it [tours its tabs and the clock](screen.md#idle-tour-and-astronomical-clock). Photo
mode adds a step to that tour: one of your photos, full screen, with the time and date in a corner. Each showing
is a different photo, picked at random, and they fade in and out gently.

### Set it up

1. Open the screen editor and go to **Tour & clock**.
2. Under **Photos**, press **Upload photos…** and choose your pictures. JPEG and PNG work, several at a time.
   They are added to the server at once; this is not part of the layout's Save.
3. Tick **Photos are part of the tour**, set how long each photo stays (5 to 600 seconds), and **Save**.

The panel follows in about 20 seconds. Leave it alone for the tour's idle time and the photos appear.

**A plain photo frame.** Turn the clock step off and skip every tab in the tour. The tour is then only photos, one
after another.

### What happens to a photo

The server prepares each picture for this screen once, when you upload it:

- It is turned upright (phone photos record which way the camera was held).
- It is cropped from the centre to fill the screen. A portrait photo loses its top and bottom.
- It is resized to the panel's 800×480 pixels, allowing for those pixels being slightly wider than tall, so
  faces and circles keep their shape on the glass.
- Its colours are smoothed for the panel's 16-bit screen, so skies and skin don't show bands.

Only that prepared picture and a small thumbnail are kept. The original file and its name are not.

### Good to know

- **Limits:** 200 photos; 25 MB per file; JPEG or PNG. Export iPhone HEIC photos as JPEG first.
- **Where they live:** on your server only, in a `photos` folder next to the notification history (the `notes`
  Docker volume; `PHOTOS_DIR` changes the place). Nothing is sent anywhere else.
- **Deleting:** press **Delete** under a thumbnail. The panel may show that photo once more if it had already
  fetched it.
- **The panel restarts once** the first time you turn photos on, about 20 seconds after you save. A photo needs
  a large share of the panel's memory, and it can only be set aside at start-up. To make the room, the weather
  radar's loop keeps 4 frames instead of 5 while photos are on.
- **One at a time:** the panel has room for one photo, so a change of photo fades through a dark screen with the
  clock still showing, for the second or two the next one takes to arrive.
- **After a restart** the panel shows a photo it kept on its SD card until it fetches a new one. It keeps one
  every few hours, not every photo, to spare the card.
- **A touch** during the tour only stops the tour, as on every other step.
- **By hand:** the same settings in `layout.json` are `"photos": true, "photo_s": 30` inside the `tour` block
  ([the tour block](layout.md#change-how-the-idle-tour-behaves)).

## Background texture

A faint pattern behind the cards on every tab, drawn by the panel itself. Choose it under **Background** in the
editor's Tour & clock view, or as `"background": "dots"` at the top level of `layout.json`.

| Name | What it is |
|------|------------|
| `none` | The plain background (the default) |
| `dots` | A faint dot every 16 pixels |
| `grid` | Faint lines every 32 pixels |
| `lines` | A faint diagonal hatch |

![The Homelab tab with the dots texture](screenshots/background-dots.png)

It is meant to be seen only when you look for it. Full-tab cards (the task boards, the weather radar) cover it.

## When something looks wrong

| What you see | What it means | What to do |
|--------------|---------------|------------|
| The editor says **set PHOTOS_DIR** in place of the upload button | The server has nowhere to keep photos (`NOTES_FILE` and `PHOTOS_DIR` are both unset) | Set one of them in `aggregator/.env`. The compose files in this repository already set `NOTES_FILE` |
| An upload says **JPEG or PNG only** | The file is another format (HEIC, WebP, a RAW file), or is damaged | Export it as JPEG |
| An upload says **too large** or **over 25 MB** | The file or its pixel count is beyond the limits | Export a smaller copy; the panel shows 800×480 anyway |
| **200 photos is the most** | The limit is reached | Delete some |
| **busy, try again** | The server prepares one photo at a time | Nothing: the editor waits and retries |
| The photo step never appears | Photos aren't ticked in the tour, there are no photos, or the panel's firmware is older than this feature | Check the Photos section and its count; update the panel ([how](how-to.md#update-the-panels-firmware)) |
| The photo step shows only the clock on a dark screen | No photo has reached the panel yet, or the server can't be reached | Wait a few seconds; then see STALE in [Troubleshooting](troubleshooting.md) |
| A photo is sideways | The file carries no rotation information | Rotate it in any photo app, export, upload again |
| The panel's log says photos are off for lack of memory | The photo's buffer didn't fit beside everything else | Restart the panel once (unplug it). If it still says so, report it as an [issue](https://github.com/zebadrabbit/deskpanel/issues) with the log line; photos stay off rather than risk the panel |
