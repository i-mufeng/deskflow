# File paste between Windows and macOS

This fork adds file copy and paste to one paired Windows and macOS desktop.
Both computers need the DFP1 file paste protocol. Windows 1.27.0.12 works
with macOS 1.27.0.10. Enable clipboard sharing, TLS and
peer fingerprint checks on the server. The normal clipboard size setting must
be nonzero. It still limits text and images, while file bytes use a separate
stream inside the same connection.

1. Select local files or directories in Explorer or Finder and copy with
   Ctrl+C on Windows or Command+C on macOS.
2. Focus a file manager or a chat composer that accepts local file pastes
   on the other computer. Use Ctrl+V on Windows or Command+V on macOS.
   You can use either computer's own keyboard without moving the pointer
   across the edge. Allow a moment for clipboard synchronization.
3. Keep the destination active. Either side can cancel in the progress
   window. If focus changes, return to the destination and paste again.
   The target app handles attachment previews, uploads, and any restrictions
   on file size or folders. Deskflow never presses Send or Enter. Some apps
   start uploading immediately on paste, so verify the conversation first.

For transfers lasting more than half a second, version 1.27.0.13 shows
progress in the bottom right of the monitor under the pointer. On Windows,
use the title bar to minimize and the taskbar to restore. On macOS the
Collapse button keeps a small progress indicator visible. Both controls
leave the transfer running. Closing the window or choosing Cancel stops it.
If you interact with the receiving computer during transfer, the files may
need a second paste in the intended conversation after completion.

Use the keyboard for the first paste. The pending offer is a private clipboard
type and does not enable the Paste menu. Known terminal and password manager
windows are excluded from automatic paste. Dragging, cut/move, network paths,
filesystem links and virtual files are outside this feature. On a Windows
keyboard controlling a Mac, the default Command modifier is the Windows key.
The Mac needs Accessibility permission for the installed Deskflow app.

## Transfer lifecycle

- On Windows, the service runs a second copy of the installed core in the
  signed-in user's session with the argument `--user-file-helper`. It can
  see Explorer file lists even when the service cannot. It uses private
  inherited pipes, requires no separate app, and exits with the core.
  A fresh worker rechecks the clipboard sequence and selection before
  streaming any file bytes as the user. The service cannot supply paths.
  Screen changes skip empty clipboards while the selection is pending.

- The server announces DFP1 in the options list. Only supporting peers reply.
  File offers carry a random ID instead of a path. The source checks the
  current local file list before honoring the request. Offers expire after
  30 minutes or when the connection changes. Copy again to renew.
- After the paste shortcut, one worker per endpoint streams a parent-first
  tree and file contents. The receiver acknowledges writes to keep at most
  eight 64 KiB frames outstanding. A SHA-256 digest covers names, structure
  and bytes. Only a complete validated tree reaches the native clipboard.
- Temporary files live in DeskflowFilePaste under the signed-in user's
  temporary directory. Allow room for staging and the destination copy.
  Failed and cancelled transfers remove their partial trees. Staged copies
  older than one day are cleaned on a subsequent receive.
- Limits are 4096 selected roots, 100000 total entries, 16 TiB of content,
  4096 characters per path and a 32 Mi-character path budget. Files must have
  portable names. Native ACLs, resource forks and extended attributes are
  not transferred. Only share files with a trusted paired computer.
- Logs contain transfer status and byte counts. If a transfer fails, check
  the Deskflow log, disk capacity, source availability and OS permissions.
  A sender will decline requests for a selection that has been replaced.
