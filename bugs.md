# Known bugs / fixes

## Preview timeout did not work (fixed)

**Status:** fixed

**Area:** filemanager preview (sixel / video frame loop)

**Symptoms:** The preview timeout feature (3s limit on preview helper commands via
`timeout 3`, and a 3s frame-read timeout for the animated ffmpeg preview) did not
work. After the changes that introduced the timeout, the video preview either hung or
stopped behaving correctly.

**Root causes found:**

1. `preview_render()` decided whether to run/stop the ffmpeg frame loop using the stale
   `preview_video_stream` (`FILE*` that was always `NULL` after switching to
   `fork()` + pipe + `poll()`), instead of the live stream state (`preview_video_read_fd`).
2. The loop was kept alive only while `preview_cached_kind == 0 && preview_cached_data == NULL`,
   but the idle hook sets `preview_cached_kind = 1` after the first frame, so the frame loop
   stopped after a single frame and the timeout logic was never exercised.
3. Frame-read failures were not distinguished from frame-read timeouts; a mere timeout
   permanently killed the preview instead of just skipping the frame.

**Fix:**

- Animation state machine in `preview_render()` now keyed off `preview_animating` and the
  live stream state, so the frame loop persists for the duration of the animation.
- `preview_read_stream_with_timeout()` now reports an explicit `*timed_out` flag; on timeout
  the frame is skipped (animation retries), on real failure the preview stops.
- Preview helper commands remain wrapped with `timeout 3` (images, video stills, ffprobe,
  text) and frame reads use `poll()` with a 3s timeout.

**Verification:** project builds cleanly; timeout mechanisms unit/runtime-verified;
rebuilt `msee` smoke-tested in a pseudo-terminal.

## MP4 preview hangs the UI in podman (fixed)

**Status:** fixed

**Area:** filemanager preview (video frame loop / sixel output)

**Symptoms:** Previewing an MP4 inside the podman sandbox started (preview pane and
progress bar appeared) but then msee stopped responding to keys. The same file
previewed fine on the native host.

**Root causes found:**

1. The idle hook feeding the preview read a whole frame with `poll(..., 3000)` per
   chunk. Every chunk that arrived reset the timeout, so a slow or I/O-throttled
   ffmpeg (typical inside a container, especially over a bind mount or VM) could keep
   the UI thread blocked far longer than 3 seconds - effectively until the frame
   completed. The hook then ran again on the next idle pass, so msee looked hung.
2. A preview helper killed by `timeout 3` (for example ImageMagick `convert` while it
   was writing sixel) left a half-written sixel image. The partial DCS sequence was
   still sent to the terminal, which then waited for the sixel terminator and ignored
   all further output - the terminal itself looked hung.
3. `timeout 3` only sends TERM, so a helper that did not die on TERM could extend the
   block.

**Fix:**

- Frame reads are now incremental and non-blocking (`poll(..., 0)`): a partially read
  frame is kept between idle passes and ffmpeg can never block the UI. A 5s stall
  watchdog stops the animation if the stream really stops producing data.
- Captured output is checked for an unterminated sixel DCS and closed with `ESC \`
  before it is written to the terminal.
- Preview helper commands use `timeout -k 1 3` so a stuck helper is killed.

**Verification:** project builds cleanly; pty test with a deliberately throttled
ffmpeg: key response latency dropped from 6.7s to <0.1s while the animation kept
rendering frames. Normal MP4 animation still runs in a pty with a sixel-capable DA1
response.
