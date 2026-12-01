# Tagbridge

Finder tags and folder looks on macOS and Windows, synced through your own
OneDrive. No server, no account, no UI of its own: Finder and Explorer are the UI.

## Windows

- **Tags ▸** in the right-click menu: colored tags with checkmarks, several per
  item, **New Tag…** (name + Finder color).
- **Customize Folder ▸** (one or many folders): macOS colors, **Symbol…**
  (Material Symbols), **Custom Icon…**, **Reset to Default**. Folders keep the
  Windows 11 folder shape, just recolored.
- **Tags** in the navigation pane: one folder per tag listing its items. Delete
  a shortcut there to untag; delete a tag's folder to delete the tag.

Install: build (`windows\build.cmd`, needs VS Build Tools), then run
`bin\tagbridge.exe /install`. Per user, no admin. Uninstall from
*Settings ▸ Apps* or `tagbridge.exe /uninstall`.

The menus are in Windows 11's new context menu through a sparse package that
the installer registers. That works without signing when Windows developer
mode is on. Without developer mode, the installer falls back to the classic
menu (*Show more options*).

**Tag dots in the file list** (Finder style, up to three overlapping): Explorer
has no API for this, so the agent loads `TagbridgeHook.dll` into each Explorer
window's process. It hooks the one call Explorer's list view uses to draw a
name (`DrawTextW` from DUI70.dll; MinHook, vendored) and draws the dots after
it. This is unsupported: if a Windows update changes how Explorer draws, the
dots stop appearing and nothing else is affected. Applies to Details and List
views; icon views (centered names) get no dots.

## macOS

Finder tags and Finder's *Customize Folder* (Tahoe) are used as they are.
`macos/install.sh` builds and starts a background agent (`uninstall.sh`
removes it). Existing Finder tags are imported on first run.

## Sync

Each device writes only its own file, `<OneDrive>/.tagbridge/<device>.tsv`,
so OneDrive never has to resolve a conflict. Per item, the newest change wins.
Items are keyed by their path inside OneDrive. Moves and renames are followed
by file ID on Windows and inode on macOS, and deletions are kept as tombstones
for 90 days. Nothing is hydrated: Files On-Demand placeholders stay online-only.
File contents and names are never touched. Folder looks use `desktop.ini` on
Windows and extended attributes on macOS. The local state
(`%LOCALAPPDATA%\Tagbridge`, `~/Library/Application Support/Tagbridge`) stays
separate from the synced files.

Symbols are drawn from Material Symbols (Apache 2.0) and map to SF Symbols names on macOS.
