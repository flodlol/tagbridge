// Tagbridge for macOS: a background agent with no UI. Finder stays the UI.
// Finder tags and Tahoe folder looks live in extended attributes, which
// OneDrive does not sync; this agent mirrors them to and from
// <OneDrive>/.tagbridge/<device>.tsv (same format as the Windows agent).
// Event driven (FSEvents, file-level, own writes ignored), single thread.
import AppKit
import CoreServices
import Foundation

let fm = FileManager.default
let home = fm.homeDirectoryForCurrentUser.path
let supportDir = home + "/Library/Application Support/Tagbridge"
let statePath = supportDir + "/state.tsv"
let tagsAttr = "com.apple.metadata:_kMDItemUserTags"
let folderAttr = "com.apple.icon.folder#S"
let folderAttrs = [folderAttr, "com.apple.icon.folder"]
let tombstoneMs: Int64 = 90 * 24 * 3600 * 1000
let tbVersion = "0.0.0-dev"  // set by build-pkg.sh; dev builds never update themselves
let releaseApi = "https://api.github.com/repos/flodlol/tagbridge/releases/latest"

func nowMs() -> Int64 { Int64(Date().timeIntervalSince1970 * 1000) }
func nfc(_ s: String) -> String { s.precomposedStringWithCanonicalMapping }
func fold(_ s: String) -> String { nfc(s).lowercased() }
func clean(_ s: String) -> String {
    s.replacingOccurrences(of: "\t", with: " ").replacingOccurrences(of: "\n", with: " ").replacingOccurrences(of: "\r", with: " ")
}
func log(_ s: String) { FileHandle.standardError.write((s + "\n").data(using: .utf8)!) }

// MARK: - State (same line format as windows/src/common.h)

struct TagDef { var name: String; var color: Int; var ts: Int64; var deleted: Bool }
struct FileEntry { var key: String; var ts: Int64; var fileId: String; var tags: [String] }
struct FolderEntry {
    var key: String; var ts: Int64; var fileId: String
    var color: Int; var kind: String; var value: String; var macJson: String
    var custom: Bool { color != 0 || kind != "-" }
}

final class State {
    var deviceId = "", deviceName = "", root = ""
    var tags: [String: TagDef] = [:]
    var files: [String: FileEntry] = [:]
    var folders: [String: FolderEntry] = [:]

    func parse(_ text: String) {
        for raw in text.split(separator: "\n") {
            var l = String(raw)
            if l.hasSuffix("\r") { l.removeLast() }
            let f = l.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
            let ts = f.count > 1 ? Int64(f[1]) ?? 0 : 0
            switch f[0] {
            case "TB1": if f.count > 1 { deviceName = f[1] }
            case "D": if f.count > 1 { deviceId = f[1] }
            case "R": if f.count > 1 { root = f[1] }
            case "T" where f.count >= 5:
                let n = nfc(f[4])
                if !n.isEmpty { tags[fold(n)] = TagDef(name: n, color: Int(f[3]) ?? 0, ts: ts, deleted: f[2] == "1") }
            case "P" where f.count >= 4:
                let k = nfc(f[3])
                if !k.isEmpty { files[fold(k)] = FileEntry(key: k, ts: ts, fileId: f[2], tags: f[4...].filter { !$0.isEmpty }.map(nfc)) }
            case "C" where f.count >= 8:
                let k = nfc(f[3])
                if !k.isEmpty {
                    folders[fold(k)] = FolderEntry(key: k, ts: ts, fileId: f[2], color: Int(f[4]) ?? 0,
                                                   kind: f[5].isEmpty ? "-" : String(f[5].prefix(1)), value: f[6], macJson: f[7])
                }
            default: break
            }
        }
    }

    func serialize(local: Bool) -> String {
        var o = "TB1\t\(deviceName)\n"
        if local { o += "D\t\(deviceId)\nR\t\(root)\n" }
        for k in tags.keys.sorted() { let d = tags[k]!; o += "T\t\(d.ts)\t\(d.deleted ? 1 : 0)\t\(d.color)\t\(d.name)\n" }
        for k in files.keys.sorted() {
            let e = files[k]!
            o += "P\t\(e.ts)\t\(local ? e.fileId : "")\t\(e.key)" + e.tags.map { "\t" + $0 }.joined() + "\n"
        }
        for k in folders.keys.sorted() {
            let e = folders[k]!
            o += "C\t\(e.ts)\t\(local ? e.fileId : "")\t\(e.key)\t\(e.color)\t\(e.kind)\t\(e.value)\t\(e.macJson)\n"
        }
        return o
    }
}

let st = State()
var syncDir = ""
var lastExport = ""
var seenRemote: [String: Date] = [:]

// MARK: - Extended attributes

func getX(_ path: String, _ name: String) -> Data? {
    let n = getxattr(path, name, nil, 0, 0, XATTR_NOFOLLOW)
    if n <= 0 { return nil }
    var d = Data(count: n)
    let r = d.withUnsafeMutableBytes { getxattr(path, name, $0.baseAddress, n, 0, XATTR_NOFOLLOW) }
    return r == n ? d : nil
}
@discardableResult func setX(_ path: String, _ name: String, _ d: Data) -> Bool {
    d.withUnsafeBytes { setxattr(path, name, $0.baseAddress, d.count, 0, XATTR_NOFOLLOW) } == 0
}
func removeX(_ path: String, _ name: String) { removexattr(path, name, XATTR_NOFOLLOW) }

func readTags(_ path: String) -> [(name: String, color: Int)] {
    guard let d = getX(path, tagsAttr),
          let arr = (try? PropertyListSerialization.propertyList(from: d, format: nil)) as? [String] else { return [] }
    return arr.compactMap { s -> (name: String, color: Int)? in
        let p = s.split(separator: "\n", maxSplits: 1, omittingEmptySubsequences: false)
        let n = nfc(String(p[0]))
        return n.isEmpty ? nil : (n, p.count > 1 ? Int(p[1]) ?? 0 : 0)
    }
}
func writeTags(_ path: String, _ tags: [String]) {
    if tags.isEmpty { removeX(path, tagsAttr); return }
    let arr = tags.map { t -> String in
        let c = st.tags[fold(t)]?.color ?? 0
        return "\(t)\n\(c)"
    }
    if let d = try? PropertyListSerialization.data(fromPropertyList: arr, format: .binary, options: 0) { setX(path, tagsAttr, d) }
}

func hasCustomIcon(_ path: String) -> Bool {
    guard let fi = getX(path, "com.apple.FinderInfo"), fi.count >= 10 else { return false }
    return (UInt16(fi[8]) << 8 | UInt16(fi[9])) & 0x0400 != 0
}

// MARK: - Paths and identity

func detectRoot() -> String? {
    let cs = home + "/Library/CloudStorage"
    let names = ((try? fm.contentsOfDirectory(atPath: cs)) ?? []).filter { $0.hasPrefix("OneDrive") }.sorted()
    // Prefer the account that already carries Tagbridge data.
    for n in names where fm.fileExists(atPath: "\(cs)/\(n)/.tagbridge") { return "\(cs)/\(n)" }
    if let n = names.first { return "\(cs)/\(n)" }
    let legacy = ((try? fm.contentsOfDirectory(atPath: home)) ?? []).filter { $0.hasPrefix("OneDrive") }.sorted()
    return legacy.first.map { "\(home)/\($0)" }
}
func keyFor(_ path: String) -> String? {
    let p = nfc(path)
    let r = nfc(st.root)
    guard p.count > r.count + 1, p.lowercased().hasPrefix(r.lowercased() + "/") else { return nil }
    return String(p.dropFirst(r.count + 1))
}
func pathFor(_ key: String) -> String { st.root + "/" + key }
func exists(_ p: String, _ isDir: UnsafeMutablePointer<ObjCBool>? = nil) -> Bool { fm.fileExists(atPath: p, isDirectory: isDir) }
func fileIdOf(_ path: String) -> String {
    var s = stat()
    return lstat(path, &s) == 0 ? "\(s.st_dev):\(s.st_ino)" : ""
}

enum Where { case here, moved(String), gone, unknown }
// Finds a moved item by device and inode (/.vol), without reading its data.
func locate(_ path: String, _ fileId: String) -> Where {
    var s = stat()
    if lstat(path, &s) == 0 { return .here }
    if errno != ENOENT { return .unknown }
    let parts = fileId.split(separator: ":")
    if parts.count != 2 { return .unknown }  // never seen here: may not have arrived yet
    let fd = open("/.vol/\(parts[0])/\(parts[1])", O_RDONLY | O_NOFOLLOW)
    if fd < 0 { return errno == ENOENT ? .gone : .unknown }
    defer { close(fd) }
    var buf = [CChar](repeating: 0, count: Int(MAXPATHLEN))
    if fcntl(fd, F_GETPATH, &buf) < 0 { return .unknown }
    let now = String(cString: buf)
    if now.contains("/.Trash/") { return .unknown }
    return .moved(now)
}

// MARK: - Folder looks

func readLook(_ path: String) -> (kind: String, value: String, json: String) {
    for a in folderAttrs {
        if let d = getX(path, a), let json = String(data: d, encoding: .utf8) {
            let obj = (try? JSONSerialization.jsonObject(with: d)) as? [String: Any]
            if let s = obj?["sym"] as? String { return ("s", clean(s), clean(json)) }
            if let e = obj?["emoji"] as? String { return ("e", clean(e), clean(json)) }
            return ("-", "", clean(json))
        }
    }
    return (hasCustomIcon(path) ? "i" : "-", "", "")
}

func fnv(_ d: Data) -> String {
    var h: UInt64 = 1469598103934665603
    for b in d { h = (h ^ UInt64(b)) &* 1099511628211 }
    return String(format: "%016llx", h)
}

func exportCustomIcon(_ path: String) -> String? {
    let img = NSWorkspace.shared.icon(forFile: path)
    let size = NSSize(width: 256, height: 256)
    guard let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: 256, pixelsHigh: 256, bitsPerSample: 8,
                                     samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB,
                                     bytesPerRow: 0, bitsPerPixel: 0) else { return nil }
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
    img.draw(in: NSRect(origin: .zero, size: size))
    NSGraphicsContext.restoreGraphicsState()
    guard let png = rep.representation(using: .png, properties: [:]) else { return nil }
    let h = fnv(png)
    try? fm.createDirectory(atPath: syncDir + "/icons", withIntermediateDirectories: true)
    let dst = "\(syncDir)/icons/\(h).png"
    if !exists(dst) { try? png.write(to: URL(fileURLWithPath: dst), options: .atomic) }
    return h
}

func applyLook(_ f: FolderEntry) {
    let path = pathFor(f.key)
    var dir: ObjCBool = false
    guard exists(path, &dir), dir.boolValue else { return }
    let cur = readLook(path)
    switch f.kind {
    case "s", "e":
        let json: String
        if !f.macJson.isEmpty { json = f.macJson } else {
            let obj = [f.kind == "s" ? "sym" : "emoji": f.value]
            json = String(data: try! JSONSerialization.data(withJSONObject: obj), encoding: .utf8)!
        }
        if cur.json != json {
            folderAttrs.forEach { removeX(path, $0) }
            setX(path, folderAttr, json.data(using: .utf8)!)
        }
    case "i":
        if let img = NSImage(contentsOfFile: "\(syncDir)/icons/\(f.value).png") {
            folderAttrs.forEach { removeX(path, $0) }
            NSWorkspace.shared.setIcon(img, forFile: path, options: [])
        }
    default:
        if !f.macJson.isEmpty { if cur.json != f.macJson { setX(path, folderAttr, f.macJson.data(using: .utf8)!) } }
        else {
            folderAttrs.forEach { removeX(path, $0) }
            if cur.kind == "i" { NSWorkspace.shared.setIcon(nil, forFile: path, options: []) }
        }
    }
    NSWorkspace.shared.noteFileSystemChanged(path)
}

// MARK: - Local changes

func ensureTagDef(_ name: String, color: Int, ts: Int64) {
    let k = fold(name)
    if var d = st.tags[k] {
        if d.deleted && ts > d.ts { d.deleted = false; d.ts = ts; st.tags[k] = d }
    } else {
        st.tags[k] = TagDef(name: name, color: color, ts: ts, deleted: false)
    }
}

// Compares one item with what was recorded. An item recorded from another
// device but never seen here yet gets that record applied instead.
@discardableResult func check(_ path: String) -> Bool {
    guard let key = keyFor(path) else { return false }
    let k = fold(key)
    var dir: ObjCBool = false
    if !exists(path, &dir) { return missing(k) }
    let now = nowMs(), fid = fileIdOf(path)
    var changed = false

    let found = readTags(path)
    for t in found { ensureTagDef(t.name, color: t.color, ts: 1) }
    let names = found.map { $0.name }
    if let e = st.files[k], e.fileId.isEmpty {
        if !e.tags.isEmpty || !names.isEmpty {
            if Set(e.tags.map(fold)) != Set(names.map(fold)) { writeTags(path, e.tags) }
            st.files[k]!.fileId = fid; changed = true
        }
    } else if Set((st.files[k]?.tags ?? []).map(fold)) != Set(names.map(fold)) {
        st.files[k] = FileEntry(key: key, ts: now, fileId: fid, tags: names); changed = true
    }

    if dir.boolValue {
        let look = readLook(path)
        if let f = st.folders[k], f.fileId.isEmpty, f.custom {
            applyLook(f); st.folders[k]!.fileId = fid; changed = true
        } else {
            let f = st.folders[k]
            let same = (f?.kind ?? "-") == look.kind && (f?.macJson ?? "") == look.json &&
                (look.kind == "i" || (f?.value ?? "") == look.value)
            if !same {
                var value = look.value
                if look.kind == "i" { value = exportCustomIcon(path) ?? "" }
                st.folders[k] = FolderEntry(key: key, ts: now, fileId: fid, color: f?.color ?? 0, kind: look.kind,
                                            value: value, macJson: look.json)
                changed = true
            }
        }
    }
    return changed
}

func tombstone(_ k: String, _ now: Int64) {
    if var e = st.files[k], !e.tags.isEmpty { e.tags = []; e.fileId = ""; e.ts = now; st.files[k] = e }
    if var f = st.folders[k], f.custom { f.color = 0; f.kind = "-"; f.value = ""; f.macJson = ""; f.fileId = ""; f.ts = now; st.folders[k] = f }
}

func missing(_ k: String) -> Bool {
    let e = st.files[k], f = st.folders[k]
    guard (e?.tags.isEmpty == false) || (f?.custom == true) else { return false }
    let key = e?.key ?? f!.key
    switch locate(pathFor(key), e?.fileId ?? f!.fileId) {
    case .here, .unknown: return false
    case .gone: tombstone(k, nowMs()); return true
    case .moved(let to):
        // Tags and looks travel with the item on macOS; record the new place.
        tombstone(k, nowMs())
        check(to)
        if let nk = keyFor(to), let f = f, f.custom, st.folders[fold(nk)]?.custom != true {
            var n = f; n.key = nk; n.ts = nowMs(); st.folders[fold(nk)] = n
        }
        return true
    }
}

// MARK: - Sync

func save() {
    try? fm.createDirectory(atPath: supportDir, withIntermediateDirectories: true)
    try? st.serialize(local: true).write(toFile: statePath, atomically: true, encoding: .utf8)
}
func export() {
    guard !syncDir.isEmpty else { return }
    try? fm.createDirectory(atPath: syncDir, withIntermediateDirectories: true)
    let data = st.serialize(local: false)
    if data == lastExport { return }
    if (try? data.write(toFile: "\(syncDir)/\(st.deviceId).tsv", atomically: true, encoding: .utf8)) != nil { lastExport = data }
}
func prune() {
    let cut = nowMs() - tombstoneMs
    st.files = st.files.filter { !($0.value.tags.isEmpty && $0.value.ts < cut) }
    st.folders = st.folders.filter { $0.value.custom || $0.value.ts >= cut }
}
func commit() { prune(); save(); export() }

func importRemote() -> Bool {
    guard let names = try? fm.contentsOfDirectory(atPath: syncDir) else { return false }
    var changed = false
    for n in names where n.hasSuffix(".tsv") && n != "\(st.deviceId).tsv" {
        let p = "\(syncDir)/\(n)"
        let mod = (try? fm.attributesOfItem(atPath: p)[.modificationDate]) as? Date ?? Date()
        if seenRemote[n] == mod { continue }
        guard let text = try? String(contentsOfFile: p, encoding: .utf8) else { continue }
        seenRemote[n] = mod
        let r = State()
        r.parse(text)
        for (k, d) in r.tags where (st.tags[k]?.ts ?? -1) < d.ts { st.tags[k] = d; changed = true }
        for (k, e) in r.files where !e.key.hasPrefix("/") && !(e.key.count > 1 && Array(e.key)[1] == ":") {
            if let cur = st.files[k], cur.ts >= e.ts { continue }
            let path = pathFor(e.key)
            var ne = e
            ne.fileId = ""
            if exists(path) { writeTags(path, e.tags); ne.fileId = fileIdOf(path) }
            for t in e.tags { ensureTagDef(t, color: 0, ts: e.ts) }
            st.files[k] = ne; changed = true
        }
        for (k, f) in r.folders where !(f.key.count > 1 && Array(f.key)[1] == ":") {
            if let cur = st.folders[k], cur.ts >= f.ts { continue }
            var nf = f
            nf.fileId = ""
            let path = pathFor(f.key)
            if exists(path) { applyLook(f); nf.fileId = fileIdOf(path) }
            st.folders[k] = nf; changed = true
        }
    }
    // Re-tag files whose tag color changed elsewhere, so Finder shows it.
    return changed
}

// Finder's own tag list (read only): names and colors, including unused tags.
var lastFinderColors: [String: Int] = [:]
func readFinderTags() -> Bool {
    let p = home + "/Library/SyncedPreferences/com.apple.finder.plist"
    guard let d = fm.contents(atPath: p),
          let plist = (try? PropertyListSerialization.propertyList(from: d, format: nil)) as? [String: Any],
          let values = plist["values"] as? [String: Any],
          let dict = (values["FinderTagDict"] as? [String: Any])?["value"] as? [String: Any],
          let list = dict["FinderTags"] as? [[String: Any]] else { return false }
    var changed = false
    var seen: [String: Int] = [:]
    for t in list {
        guard let n = t["n"] as? String, !n.isEmpty else { continue }
        let c = t["l"] as? Int ?? 0, k = fold(n)
        seen[k] = c
        if st.tags[k] == nil { st.tags[k] = TagDef(name: nfc(n), color: c, ts: 1, deleted: false); changed = true }
        else if let old = lastFinderColors[k], old != c, var d = st.tags[k] {
            d.color = c; d.ts = nowMs(); st.tags[k] = d; changed = true  // color changed in Finder
        }
    }
    lastFinderColors = seen
    return changed
}

func spotlightTagged() -> [String] {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/usr/bin/mdfind")
    p.arguments = ["-0", "-onlyin", st.root, "kMDItemUserTags == '*'"]
    let pipe = Pipe()
    p.standardOutput = pipe
    p.standardError = FileHandle.nullDevice
    guard (try? p.run()) != nil else { return [] }
    let d = pipe.fileHandleForReading.readDataToEndOfFile()
    p.waitUntilExit()
    return String(decoding: d, as: UTF8.self).split(separator: "\0").map(String.init)
}

// Catches anything events missed: tagged files via Spotlight, recorded items by stat.
func reconcile(full: Bool) {
    var changed = readFinderTags()
    for p in spotlightTagged() { changed = check(p) || changed }
    for (k, e) in st.files where !e.tags.isEmpty { if !exists(pathFor(e.key)) { changed = missing(k) || changed } }
    for (k, f) in st.folders where f.custom { if !exists(pathFor(f.key)) { changed = missing(k) || changed } }
    if full {
        // First run: folder looks are not in Spotlight, so walk the folders once.
        let url = URL(fileURLWithPath: st.root)
        if let en = fm.enumerator(at: url, includingPropertiesForKeys: [.isDirectoryKey], options: [.skipsPackageDescendants]) {
            for case let u as URL in en {
                if u.lastPathComponent == ".tagbridge" { en.skipDescendants(); continue }
                if (try? u.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) == true { changed = check(u.path) || changed }
            }
        }
    }
    changed = importRemote() || changed
    if changed { commit() }
}

// MARK: - Events

var pendingPaths = Set<String>()
var flushScheduled = false
let interesting = FSEventStreamEventFlags(kFSEventStreamEventFlagItemCreated | kFSEventStreamEventFlagItemRemoved |
    kFSEventStreamEventFlagItemRenamed | kFSEventStreamEventFlagItemXattrMod | kFSEventStreamEventFlagItemFinderInfoMod |
    kFSEventStreamEventFlagMustScanSubDirs)

func flush() {
    flushScheduled = false
    let paths = pendingPaths
    pendingPaths.removeAll()
    var changed = false, remote = false
    for p in paths {
        if p.hasPrefix(syncDir) { remote = true; continue }
        let name = (p as NSString).lastPathComponent
        if name.lowercased() == "desktop.ini" { chflags(p, UInt32(UF_HIDDEN)); continue }  // Windows folder looks
        changed = check(p) || changed
        if !exists(p), let key = keyFor(p) {
            let pre = fold(key) + "/"  // a moved/removed folder takes its contents along
            for k in Array(st.files.keys) + Array(st.folders.keys) where k.hasPrefix(pre) { changed = missing(k) || changed }
        }
    }
    if remote { changed = importRemote() || changed }
    if changed { commit() }
}

func startEvents() {
    var ctx = FSEventStreamContext(version: 0, info: nil, retain: nil, release: nil, copyDescription: nil)
    let cb: FSEventStreamCallback = { _, _, n, paths, flags, _ in
        let arr = unsafeBitCast(paths, to: NSArray.self) as! [String]
        for i in 0..<n where flags[i] & interesting != 0 {
            if flags[i] & FSEventStreamEventFlags(kFSEventStreamEventFlagMustScanSubDirs) != 0 {
                DispatchQueue.main.async { reconcile(full: false) }
            }
            pendingPaths.insert(arr[i])
        }
        if !flushScheduled {
            flushScheduled = true
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { flush() }
        }
    }
    let flags = UInt32(kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagUseCFTypes | kFSEventStreamCreateFlagIgnoreSelf)
    guard let s = FSEventStreamCreate(nil, cb, &ctx, [st.root] as CFArray,
                                      FSEventStreamEventId(kFSEventStreamEventIdSinceNow), 2.0, flags) else { return }
    FSEventStreamSetDispatchQueue(s, DispatchQueue.main)
    FSEventStreamStart(s)
}

// MARK: - Main

// MARK: - Updates

// Once a day: if the latest GitHub release is newer, download its universal
// binary, check that it runs and reports that version, swap it in and let
// launchd restart the agent. All in the user's own folder: no admin needed.
func newer(_ a: String, _ b: String) -> Bool {
    let x = a.split(separator: ".").map { Int($0) ?? 0 }, y = b.split(separator: ".").map { Int($0) ?? 0 }
    for i in 0..<3 {
        let p = i < x.count ? x[i] : 0, q = i < y.count ? y[i] : 0
        if p != q { return p > q }
    }
    return false
}

func checkForUpdate() {
    if tbVersion.contains("dev") { return }
    var req = URLRequest(url: URL(string: releaseApi)!)
    req.setValue("Tagbridge-updater", forHTTPHeaderField: "User-Agent")
    URLSession.shared.dataTask(with: req) { data, _, _ in
        guard let data, let j = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
              var tag = j["tag_name"] as? String else { return }
        if tag.hasPrefix("v") { tag.removeFirst() }
        guard newer(tag, tbVersion), let assets = j["assets"] as? [[String: Any]],
              let link = assets.compactMap({ $0["browser_download_url"] as? String }).first(where: { $0.hasSuffix("/tagbridge-macos") }),
              let url = URL(string: link) else { return }
        URLSession.shared.downloadTask(with: url) { file, _, _ in
            guard let file, let me = Bundle.main.executablePath else { return }
            let tmp = me + ".new"
            try? fm.removeItem(atPath: tmp)
            guard (try? fm.moveItem(at: file, to: URL(fileURLWithPath: tmp))) != nil else { return }
            chmod(tmp, 0o755)
            let p = Process()
            p.executableURL = URL(fileURLWithPath: tmp)
            p.arguments = ["--version"]
            let pipe = Pipe()
            p.standardOutput = pipe
            guard (try? p.run()) != nil else { return }
            p.waitUntilExit()
            let out = String(decoding: pipe.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
            guard out.trimmingCharacters(in: .whitespacesAndNewlines) == tag, rename(tmp, me) == 0 else {
                try? fm.removeItem(atPath: tmp)
                return
            }
            log("Tagbridge: updated to \(tag)")
            let k = Process()
            k.executableURL = URL(fileURLWithPath: "/bin/launchctl")
            k.arguments = ["kickstart", "-k", "gui/\(getuid())/app.tagbridge.agent"]
            try? k.run()
        }.resume()
    }.resume()
}

if CommandLine.arguments.contains("--version") {
    print(tbVersion)
    exit(0)
}
setpriority(PRIO_PROCESS, 0, 10)
if let text = try? String(contentsOfFile: statePath, encoding: .utf8) { st.parse(text) }
let firstRun = st.deviceId.isEmpty
if firstRun { st.deviceId = UUID().uuidString }
st.deviceName = "Mac " + (Host.current().localizedName ?? "")
guard let root = detectRoot() else { log("Tagbridge: no OneDrive folder found"); exit(1) }
st.root = root
syncDir = root + "/.tagbridge"
lastExport = (try? String(contentsOfFile: "\(syncDir)/\(st.deviceId).tsv", encoding: .utf8)) ?? ""
_ = readFinderTags()
reconcile(full: firstRun)
commit()
startEvents()
Timer.scheduledTimer(withTimeInterval: 30 * 60, repeats: true) { _ in reconcile(full: false) }
DispatchQueue.main.asyncAfter(deadline: .now() + 120) { checkForUpdate() }
Timer.scheduledTimer(withTimeInterval: 24 * 3600, repeats: true) { _ in checkForUpdate() }
RunLoop.main.run()
