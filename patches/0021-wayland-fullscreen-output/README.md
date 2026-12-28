# Move a fullscreen window to another output on Wayland

On KWin, stock SDL cannot move a window that is already fullscreen to another display. For example, an app calls `SDL_SetWindowPosition` with the origin of the second display. The call returns true, but the window stays on the first display. `SDL_SetWindowFullscreenMode` with a mode of the other display has the same problem.

SDL sends `xdg_toplevel.set_fullscreen` with the new output. KWin ignores it when the window is already fullscreen. By its source, GNOME does the same.

The patch sends `unset_fullscreen` before `set_fullscreen` when an app moves a fullscreen window to another output. It does this for plain xdg-toplevel windows and for libdecor windows. SDL uses libdecor by default when the compositor draws no window decorations, as on GNOME.

KWin answers both requests with one configure event, so the app sees only the move. A compositor that answers each request makes the app get `SDL_EVENT_WINDOW_LEAVE_FULLSCREEN` and then `SDL_EVENT_WINDOW_ENTER_FULLSCREEN`.

The patch also applies a new fullscreen mode at once when the window is fullscreen but not on an output yet. A compositor may send no configure event then, because the window stays fullscreen, and SDL would keep the old size.

## Difference from upstream

The patch is based on upstream's `efcc2ebad`, which is on `main` but was not on `release-3.4.x` on 2026-12-28. It differs in two ways:

- Upstream does not change libdecor windows.
- Upstream also sends `unset_fullscreen` while it handles a configure event. In exclusive fullscreen, on a compositor that answers each request, that never ends: SDL enters fullscreen, leaves and enters again, and the app hangs. The patch never does it there. So when the compositor itself puts a window with an exclusive mode in fullscreen on the wrong output, KWin still ignores SDL's request to move it, as with stock SDL.

## When to drop it

When an SDL release contains `efcc2ebad`, the patch stops applying. Check then whether upstream handles libdecor windows and no longer repeats the requests without end. Drop only what upstream covers.

## Testing

No test in this repo covers it, because it needs a compositor with two outputs. It was checked with SDL 3.4.22, on xdg-toplevel and libdecor windows:

- On KWin 6.8.4, started with `kwin_wayland --virtual --output-count 2 --width 1280 --height 720`, a fullscreen window moves to the second display and back. With stock SDL it stays on the first.
- On a small Wayland server, not kept here, that answers each request or merges the answers, and that ignores a repeated `set_fullscreen` or not. The window moves in every combination, in desktop and in exclusive fullscreen, and the requests end.

It was not checked on GNOME.

To check it by hand, start KWin as above and run an app in it that creates a window with `SDL_WINDOW_FULLSCREEN` and presents frames. Call `SDL_SetWindowPosition` with the origin of the second display's bounds, and then `SDL_GetDisplayForWindow`. It must return the second display. Set `SDL_VIDEO_WAYLAND_PREFER_LIBDECOR=1` to check a libdecor window.
