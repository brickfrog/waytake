# Waytake

Waytake is a GTK4 screen recorder for Wayland. Region, Window and Display all use the desktop ScreenCast portal, PipeWire and GStreamer.

## Recording

Choose a mode, then click **Preview target**. The desktop asks which source to share.

| Mode | Choose in the system picker | What the recording includes |
| --- | --- | --- |
| Region | A display | A fixed rectangle you draw on a fullscreen snapshot |
| Window | A window | The selected window, following it as it moves on niri |
| Display | A display | Everything visible on the shared display, including the recorder controls if visible |

**Region** receives a stream of the entire shared display. Drag across the snapshot to draw a rectangle. Drag a corner to resize it, or draw again. Press Enter or click **Use region** to preview the crop. Escape cancels selection. The size shown is in stream pixels, so the selection works with fractional scaling and with a preview on a different monitor.

Only pixels inside the confirmed rectangle are copied into the recording pipeline. If the stream changes resolution, the recorder ends the capture and finalizes any recording in progress. Select the region again for the new layout.

Check the live preview and move the controls out of the way. Click **Start recording** to begin, optionally after a three-second countdown. Preview pauses during recording. The timer, file size, average bitrate and optional audio meter remain available. **Stop and save** finalizes the recording. **Discard** deletes the current file, including while it is saving.

- With the main window focused, **Ctrl+R** prepares the preview or starts recording. **Ctrl+Shift+R** cancels the preview or countdown, or stops and saves.
- Play the last recording inline, see its length, resolution and size, or open the video or its folder.
- Waytake saves preferences in `$XDG_CONFIG_HOME/waytake/settings.ini` (normally `~/.config/waytake/settings.ini`). The system picker chooses the display each time.

## Encoding and performance

| Container | Available video codecs | Optional audio |
| --- | --- | --- |
| MP4 | H.264, H.265 | AAC |
| WebM | VP9, AV1 | Opus |
| Matroska | H.264, H.265, VP9, AV1 | AAC |

Start with H.264 software, the Very fast preset and 30 fps. For a busy 4K display, try a smaller region or VA-API on compatible hardware. H.264 and H.265 software encoders use zero-latency tuning. VP9 and AV1 use real-time settings. Under load, the recorder drops stale raw frames to limit the time spent waiting for the encoder.

The first frame sets the recording size, rounded up to even dimensions for 4:2:0 and adjusted to the hardware encoder’s supported range when needed. Resizing a window preserves its aspect ratio within that frame and adds black borders when needed. Start uses the latest preview frame when available. If a window has yet to appear, recording waits for its first frame. When the source stops changing, the last frame repeats to keep video and audio moving together.

## Build and test

Install a C compiler, Make, pkg-config and development files for GTK4 4.12 or newer, libportal-gtk4, libpipewire-0.3 and GStreamer including gstreamer-app-1.0.

```sh
make
make check
./waytake
```

Runtime requirements include the following.

- A working ScreenCast portal and PipeWire. The reader accepts linear BGRx and BGRA streams, including DMA-BUF and shared-memory buffers.
- GStreamer 1.22 or newer with `videorate`, `videoconvertscale`, and matching encoder, parser and muxer plugins. For H.264 MP4, use `x264enc`, `h264parse` and `mp4mux`. VA-API also requires a compatible device and driver.
- Audio uses `pulsesrc` with PulseAudio or PipeWire-Pulse, plus `avenc_aac` or `opusenc`. Install `pactl` to list individual sources and `level` for the meter. Inline playback uses GTK’s GStreamer media backend and the matching decoders.

`make check` covers codec choices, real encoding with synthetic frames, region boundaries, resizing and disconnection. `make check-screen` runs GTK on a temporary headless Sway display and uses a private PipeWire server. It substitutes a video test pattern for the interactive portal selection and verifies saved dimensions with ffprobe. It needs Sway, PipeWire, WirePlumber, pw-cli, gst-launch-1.0 with pipewiresink and videotestsrc, H.264 encoding plugins and ffprobe.

## Upgrading

Waytake imports `wf-recorder-control/settings.ini` from the same configuration directory on first launch. It leaves the original file intact and keeps existing Waytake settings. Old display names, FFmpeg arguments and damage settings are ignored.

Update launchers and key bindings to run `waytake`. The new GTK application ID is `io.github.brickfrog.Waytake`. Update any compositor rules that match the old ID.

## niri setup

Run niri as a session with PipeWire and a working ScreenCast backend such as `xdg-desktop-portal-gnome`. If `~/.config/xdg-desktop-portal/portals.conf` overrides portal selection, put this under the existing `[preferred]` section.

```ini
org.freedesktop.impl.portal.ScreenCast=gnome
```

To keep the controls accessible, add this optional rule to `~/.config/niri/config.kdl` and run `niri validate`.

```kdl
window-rule {
    match app-id=r#"^io\.github\.brickfrog\.Waytake$"#
    open-floating true
}
```
