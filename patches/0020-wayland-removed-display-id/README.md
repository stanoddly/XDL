# Never return a removed display from SDL_GetDisplayForWindow on Wayland

On Wayland, stock SDL can return the ID of a removed display from `SDL_GetDisplayForWindow`. For example, the only monitor disconnects for 3 seconds while an app runs. SDL removes the display, but `SDL_GetDisplayForWindow` still returns its ID, and `SDL_GetDisplayBounds` with that ID fails with "Invalid display". The ID stays wrong until the window enters another output.

The ID is kept in two places, and this patch handles both:

- The Wayland backend keeps the last display of each window. The patch clears it when that display is removed. It is not cleared when the window only leaves the output, because a minimized window can be on no output and still needs its last display.
- A window in exclusive fullscreen has the display's ID in its fullscreen mode, and `SDL_GetDisplayForWindow` returns that ID first. The patch ignores it when the display is no longer connected. This check is in `SDL_video.c`, so it applies to every platform.

`SDL_GetDisplayForWindow` then falls back as stock SDL does when a backend knows no display: to the display nearest to the window's position, and then to the primary display. With no display left it returns 0, its documented failure value. An app must still handle the 0, because `SDL_GetDisplayBounds(0)` also fails.

## When to drop it

Drop a commit when upstream fixes its part. On 2026-12-19, upstream `main` still kept the last display's ID when the display was removed.

## Testing

No test in this repo covers it, because it needs a compositor that removes an output. It was checked with a small Wayland server, not kept here, that removes the output a window is on and adds it back. The cases were one and two outputs, each windowed and in exclusive fullscreen. After the removal, stock SDL 3.4.22 returned the removed display's ID in all of them. With the patch, it returns the other display, or 0 when none is left. After the output returns and the window enters it, it returns the new display's ID.

To check it by hand, run an app on a Wayland compositor that calls `SDL_GetDisplayForWindow` and `SDL_GetDisplays` each second and logs both. Disconnect the monitor the window is on and connect it again. The first must always return 0 or an ID that the second lists.
