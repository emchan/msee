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
