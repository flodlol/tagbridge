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

Limitations: the menus are in the classic context menu (*Show more options* /
Shift+F10). Explorer has no supported way to draw colored dots next to file
names without injecting code into it, so tags show in the menu and the sidebar.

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
