// The game's saves on the phone: export and import as a zip through the system file picker, local backups (kept
// automatically before every start, before an import and before a restore), and restoring one. Only used from the
// launcher, while the game runtime is not running.
// The live save root is files/android/user-data/save/<uid> (runtime/fs_host.c): <uid> is account.uid, two
// little-endian 64-bit halves {lo, hi}, written as hex of hi then lo. A missing account.uid is created as the runtime
// would (16 random non-zero bytes), so saves imported before the first start land where the game looks.
// An imported zip may come from this app, from another copy of the game's port, or from a save manager: its save root
// is the shallowest folder holding a slot's progress file or a marker file (common/GameProfile.ets saveSlot and
// saveMarkers; the newest one when several sit at that depth). While a game's save files are not known (saveSlot ''):
// else the folder this app's export is zipped under (GameProfile.saveZip), else, for a zip named as this app names its
// exports, its top; the save root counts as one save when it has files, and any file in it may be as big as a known
// save file. Archives with links, more than 500 files or 128 MB under the root, or an oversized file are refused.
import { fileIo as fs, picker } from '@kit.CoreFileKit';
import { zlib } from '@kit.BasicServicesKit';
import { cryptoFramework } from '@kit.CryptoArchitectureKit';
import { common } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { GameProfile } from '../../common/GameProfile';

const KEEP_BACKUPS: number = 10;
const MAX_FILES: number = 500;
const MAX_TOTAL: number = 128 * 1024 * 1024;
const MAX_KNOWN_FILE: number = 32 * 1024 * 1024;
const MAX_OTHER_FILE: number = 1024 * 1024;

export class SaveSlot {
  index: number;
  time: number;   // seconds since 1970, the slot's progress file's modification time
  constructor(index: number, time: number) { this.index = index; this.time = time; }
}

export class SaveBackup {
  name: string;
  path: string;
  time: number;
  slots: number;
  constructor(name: string, path: string, time: number, slots: number) {
    this.name = name; this.path = path; this.time = time; this.slots = slots;
  }
}

function two(n: number): string { return n < 10 ? '0' + n : String(n); }

export function formatTime(seconds: number): string {
  const d = new Date(seconds * 1000);
  return d.getFullYear() + '-' + two(d.getMonth() + 1) + '-' + two(d.getDate()) + ' ' + two(d.getHours()) + ':' + two(d.getMinutes());
}

function stamp(d: Date): string {
  return '' + d.getFullYear() + two(d.getMonth() + 1) + two(d.getDate()) + '-' + two(d.getHours()) + two(d.getMinutes()) +
    two(d.getSeconds());
}

function hexByte(b: number): string { return (b < 16 ? '0' : '') + b.toString(16); }

export class SaveStore {
  // All panels share the two scratch folders. A second panel may be opened while the first awaits a picker.
  private static transferring: boolean = false;
  static transferActive(): boolean { return SaveStore.transferring; }
  canImport: () => boolean = () => true;

  private filesDir: string;
  private cacheDir: string;

  constructor(filesDir: string, cacheDir: string) { this.filesDir = filesDir; this.cacheDir = cacheDir; }

  private profile(): string { return this.filesDir + '/android/user-data'; }
  backupsDir(): string { return this.filesDir + '/android/save-backups'; }

  // Run this even on a direct start, before the runtime can make a new live folder.
  prepare(): void {
    if (SaveStore.transferActive()) throw new Error('正在处理存档，请稍后再启动');
    this.root(false);
  }

  private static readLocalId(path: string): Uint8Array {
    if (fs.statSync(path).size !== 16) throw new Error('存档标识长度不正确，已保留原文件');
    const buf = new ArrayBuffer(16);
    const f = fs.openSync(path, fs.OpenMode.READ_ONLY);
    try {
      if (fs.readSync(f.fd, buf) !== 16) throw new Error('存档标识读取不完整，请重试');
    } finally {
      fs.closeSync(f);
    }
    const id = new Uint8Array(buf);
    if (id.every((b: number) => b === 0)) throw new Error('存档标识无效，已保留原文件');
    return id;
  }

  private static writeNewLocalId(path: string, id: Uint8Array): void {
    const temp = path + '.incoming';
    try {
      const f = fs.openSync(temp, fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
      try {
        if (fs.writeSync(f.fd, id.buffer.slice(id.byteOffset, id.byteOffset + 16)) !== 16) {
          throw new Error('存档标识写入不完整，请重试');
        }
        fs.fsyncSync(f.fd);
      } finally {
        fs.closeSync(f);
      }
      const check = SaveStore.readLocalId(temp);
      for (let i = 0; i < 16; i++) {
        if (check[i] !== id[i]) throw new Error('存档标识回读不一致，请重试');
      }
      if (fs.accessSync(path)) throw new Error('存档标识已发生变化，请重新导入');
      fs.renameSync(temp, path);
    } finally {
      try {
        if (fs.accessSync(temp)) fs.unlinkSync(temp);
      } catch (e) {
        hilog.warn(0x4D47, 'NGSaves', 'temporary identifier cleanup failed');
      }
    }
  }

  // Only an absent file can be created. Never truncate or regenerate an existing invalid identifier.
  root(create: boolean): string | undefined {
    const uidPath = this.profile() + '/account.uid';
    let id: Uint8Array;
    if (fs.accessSync(uidPath)) {
      id = SaveStore.readLocalId(uidPath);
    } else if (create) {
      const random = cryptoFramework.createRandom();
      do { id = random.generateRandomSync(16).data; } while (id.every((b: number) => b === 0));
      SaveStore.ensureDir(this.profile());
      SaveStore.writeNewLocalId(uidPath, id);
    } else {
      return undefined;
    }
    let name = '';
    for (let b = 15; b >= 8; b--) name += hexByte(id[b]);   // hi
    for (let b = 7; b >= 0; b--) name += hexByte(id[b]);    // lo
    return SaveStore.recoverRoot(this.profile() + '/save/' + name);
  }

  private static recoverRoot(root: string): string {
    // An interruption between the two directory renames leaves the complete old root here.
    if (!fs.accessSync(root) && fs.accessSync(root + '.previous')) fs.renameSync(root + '.previous', root);
    return root;
  }

  static files(dir: string): string[] {
    if (!fs.accessSync(dir)) return [];
    return fs.listFileSync(dir, { recursion: true }).map((p: string) => p.startsWith('/') ? p.substring(1) : p);
  }

  // The slots in a save root: every file whose path matches GameProfile.saveSlot; with saveSlot '' (not known yet) the
  // root itself as slot 0, at its newest file's time, when it has files.
  static slots(dir: string | undefined): SaveSlot[] {
    const out: SaveSlot[] = [];
    if (dir === undefined || !fs.accessSync(dir)) return out;
    if (GameProfile.saveSlot.length === 0) {
      let newest = -1;
      for (const rel of SaveStore.files(dir)) {
        const st = fs.statSync(dir + '/' + rel);
        if (!st.isDirectory()) newest = Math.max(newest, st.mtime);
      }
      if (newest >= 0) out.push(new SaveSlot(0, newest));
      return out;
    }
    const slot = new RegExp('^' + GameProfile.saveSlot + '$');
    for (const rel of SaveStore.files(dir)) {
      const m = slot.exec(rel);
      if (m === null) continue;
      out.push(new SaveSlot(m.length > 1 && m[1] !== undefined ? Number(m[1]) : 0, fs.statSync(dir + '/' + rel).mtime));
    }
    return out.sort((a: SaveSlot, b: SaveSlot) => a.index - b.index);
  }


  currentSlots(): SaveSlot[] { return SaveStore.slots(this.root(false)); }

  private static copyTree(src: string, dst: string): number {
    return SaveStore.copySelected(src, dst, SaveStore.files(src));
  }

  private static copySelected(src: string, dst: string, files: string[]): number {
    if (files.length === 0) throw new Error('没有可复制的存档，当前存档未更改');
    SaveStore.ensureDir(dst);
    for (const rel of files) {
      const to = dst + '/' + rel;
      const cut = to.lastIndexOf('/');
      SaveStore.ensureDir(to.substring(0, cut));
      const from = src + '/' + rel;
      fs.copyFileSync(from, to);
      if (fs.statSync(from).size !== fs.statSync(to).size) throw new Error('存档复制不完整：' + rel);
    }
    return files.length;
  }

  // fs.mkdirSync(path, true) throws 'File exists' when the last folder is already there (it is not mkdir -p), so a
  // second file in one folder stopped every backup, import, restore and export; make folders only when missing.
  private static ensureDir(dir: string): void { if (!fs.accessSync(dir)) fs.mkdirSync(dir, true); }

  private static remove(dir: string): void { if (fs.accessSync(dir)) fs.rmdirSync(dir); }

  backups(): SaveBackup[] {
    const dir = this.backupsDir();
    if (!fs.accessSync(dir)) return [];
    const out: SaveBackup[] = [];
    for (const name of fs.listFileSync(dir)) {
      if (name === '.pending') continue;   // a partial snapshot is never offered for restore
      const path = dir + '/' + name;
      if (!fs.statSync(path).isDirectory()) continue;
      out.push(new SaveBackup(name, path, fs.statSync(path).mtime, SaveStore.slots(path).length));
    }
    return out.sort((a: SaveBackup, b: SaveBackup) => b.name.localeCompare(a.name));
  }

  private static cleanup(dir: string): void {
    try { SaveStore.remove(dir); } catch (e) {
      hilog.warn(0x4D47, 'NGSaves', 'temporary directory cleanup failed');
    }
  }

  // Only publish a complete snapshot. Two requests in the same second must never merge their files.
  private snapshot(reason: string): string {
    const root = this.root(false);
    if (root === undefined) return '';
    const files = SaveStore.files(root);
    if (files.length === 0) return '';
    const dir = this.backupsDir();
    const base = stamp(new Date()) + '-' + reason;
    let name = base;
    let serial = 0;
    while (fs.accessSync(dir + '/' + name)) name = base + '-' + two(++serial);
    const temp = dir + '/.pending';
    SaveStore.remove(temp);
    try {
      SaveStore.copySelected(root, temp, files);
      fs.renameSync(temp, dir + '/' + name);
    } finally {
      SaveStore.cleanup(temp);
    }
    return name;
  }

  // Rotation is maintenance after commit. Never delete the snapshot just published, even if the clock moved back.
  private rotate(keep: string): void {
    if (keep.length === 0) return;
    try {
      let retained = 1;
      for (const backup of this.backups()) {
        if (backup.name === keep) continue;
        if (retained++ >= KEEP_BACKUPS) SaveStore.remove(backup.path);
      }
    } catch (e) {
      hilog.warn(0x4D47, 'NGSaves', 'backup retention cleanup failed');
    }
  }

  backup(reason: string): string {
    const name = this.snapshot(reason);
    this.rotate(name);
    return name;
  }

  // Before every start: a backup when the saves changed since the last automatic one.
  autoBackup(): string {
    const root = this.root(false);
    if (root === undefined) return '';
    let signature = '';
    for (const rel of SaveStore.files(root).sort()) {
      const st = fs.statSync(root + '/' + rel);
      signature += rel + ':' + st.size + ':' + st.mtime + ';';
    }
    if (signature.length === 0) return '';
    const marker = this.backupsDir() + '/last-auto.txt';
    if (fs.accessSync(marker)) {
      const saved = fs.readTextSync(marker);
      const cut = saved.indexOf('\n');
      if (cut > 0 && saved.substring(cut + 1) === signature &&
        fs.accessSync(this.backupsDir() + '/' + saved.substring(0, cut))) return '';
    }
    const name = this.backup('auto');
    if (name.length > 0) {
      try {
        const f = fs.openSync(marker, fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
        try { fs.writeSync(f.fd, name + '\n' + signature); } finally { fs.closeSync(f); }
      } catch (e) {
        // The snapshot is complete. A missing marker just makes the next launch back up again.
        hilog.warn(0x4D47, 'NGSaves', 'automatic backup marker update failed');
      }
    }
    return name;
  }

  // Stage the selected data first. At the retention limit the selection can itself be the oldest backup.
  // Each rename stays on the same filesystem. The previous tree remains available until activation succeeds.
  private replaceRootWith(source: string, files: string[], reason: string): void {
    if (files.length === 0) throw new Error('备份不存在或没有存档，当前存档未更改');
    const root = this.root(true);
    if (root === undefined) throw new Error('无法建立存档账号');
    const stage = root + '.incoming';
    const previous = root + '.previous';
    SaveStore.remove(stage);
    try {
      SaveStore.copySelected(source, stage, files);
      const hadRoot = fs.accessSync(root);
      const kept = this.snapshot(reason);
      if (hadRoot) {
        SaveStore.remove(previous);
        fs.renameSync(root, previous);
      }
      try {
        fs.renameSync(stage, root);
      } catch (e) {
        if (hadRoot) SaveStore.recoverRoot(root);
        throw new Error('存档切换失败：' + String(e));
      }
      SaveStore.cleanup(previous);
      this.rotate(kept);
    } finally {
      SaveStore.cleanup(stage);
    }
  }

  restore(b: SaveBackup): void {
    if (SaveStore.transferActive()) throw new Error('正在处理其他存档操作');
    this.replaceRootWith(b.path, SaveStore.files(b.path), 'before-restore');
  }

  private static copyStream(fromFd: number, toFd: number): void {
    const buf = new ArrayBuffer(1024 * 1024);
    for (;;) {
      const n = fs.readSync(fromFd, buf);
      if (n === 0) break;
      if (n < 0) throw new Error('存档读取失败');
      let offset = 0;
      while (offset < n) {
        const data = offset === 0 ? buf : buf.slice(offset, n);
        const written = fs.writeSync(toFd, data, { length: n - offset });
        if (written <= 0 || written > n - offset) throw new Error('存档写入不完整');
        offset += written;
      }
    }
  }

  private static copyDocument(source: string, destination: string, mode: number): void {
    const from = fs.openSync(source, fs.OpenMode.READ_ONLY);
    try {
      const to = fs.openSync(destination, mode);
      try { SaveStore.copyStream(from.fd, to.fd); } finally { fs.closeSync(to); }
    } finally {
      fs.closeSync(from);
    }
  }

  // Zip the current saves and let the player choose where to keep the file. Returns the file name, or '' if cancelled.
  async exportZip(context: common.UIAbilityContext): Promise<string> {
    if (SaveStore.transferActive()) throw new Error('正在处理其他存档操作');
    const root = this.root(false);
    if (root === undefined || SaveStore.files(root).length === 0) throw new Error('还没有存档');
    const work = this.cacheDir + '/save-export';
    SaveStore.transferring = true;
    try {
      SaveStore.remove(work);
      const stage = work + '/' + GameProfile.saveZip;
      SaveStore.copyTree(root, stage);
      const name = GameProfile.saveZip + ' ' + stamp(new Date()) + '.zip';
      const zip = work + '/' + name;
      await zlib.compressFile(stage, zip, { level: zlib.CompressLevel.COMPRESS_LEVEL_DEFAULT_COMPRESSION });
      const options = new picker.DocumentSaveOptions();
      options.newFileNames = [name];
      const uris = await new picker.DocumentViewPicker(context).save(options);
      if (uris.length === 0) return '';
      SaveStore.copyDocument(zip, uris[0], fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
      return name;
    } finally {
      SaveStore.transferring = false;
      SaveStore.cleanup(work);
    }
  }

  private static junk(path: string): boolean {
    const name = path.substring(path.lastIndexOf('/') + 1);
    return path.startsWith('__MACOSX/') || path.includes('/__MACOSX/') || name === '.DS_Store' || name === 'Thumbs.db' ||
      name === 'desktop.ini' || name.startsWith('._');
  }

  // Whether a picked file's name is one this app gives its exports ('<saveZip> <time>.zip').
  static exportName(uri: string): boolean {
    let name = uri.substring(uri.lastIndexOf('/') + 1);
    try {
      name = decodeURIComponent(name);
    } catch (e) {
      // not percent-encoded: the name as it is
    }
    return name.startsWith(GameProfile.saveZip + ' ') && name.toLowerCase().endsWith('.zip');
  }

  // The save root inside an unpacked archive: '' (its top) or 'dir/sub/'. Without a slot or marker file, and only while
  // the game's save files are not known: the folder this app's export is zipped under when everything is in it, else
  // the top of a zip named as this app's exports are (fromThisApp).
  static pickRoot(base: string, files: string[], fromThisApp: boolean = false): string {
    const roots: Map<string, number> = new Map<string, number>();
    const slot = GameProfile.saveSlot.length > 0 ? new RegExp('^(?:(.*)\\/)?' + GameProfile.saveSlot + '$') : undefined;
    for (const p of files) {
      let root: string | undefined = undefined;
      const name = p.substring(p.lastIndexOf('/') + 1);
      if (GameProfile.saveMarkers.indexOf(name) >= 0) root = p.substring(0, p.length - name.length);
      const m = slot !== undefined ? slot.exec(p) : null;
      if (m !== null) {
        const dir: string = m[1] ?? '';
        root = dir.length > 0 ? dir + '/' : '';
      }
      if (root === undefined) continue;
      const t = m !== null ? fs.statSync(base + '/' + p).mtime : -1;
      roots.set(root, Math.max(roots.get(root) ?? -1, t));
    }
    const names: string[] = Array.from(roots.keys());
    if (names.length === 0) {
      // Only while the game's save files are not known: a game that knows them needs them in the archive, as before.
      if (GameProfile.saveSlot.length === 0 && files.length > 0) {
        const folder = GameProfile.saveZip + '/';
        if (files.every((p: string) => p.startsWith(folder))) return folder;
        if (fromThisApp) return '';
      }
      throw new Error('压缩包里没有找到存档（需要' + (GameProfile.saveExample.length > 0 ? ' ' + GameProfile.saveExample +
        ' 这样的文件' : '本应用导出的“' + GameProfile.saveZip + '”文件夹') + '）');
    }
    let best: string = names[0];
    for (const r of names) {
      const depth = r.split('/').length, bestDepth = best.split('/').length;
      if (depth < bestDepth || (depth === bestDepth && (roots.get(r) ?? -1) > (roots.get(best) ?? -1))) best = r;
    }
    return best;
  }

  // Let the player pick a zip, check it, back the current saves up and put the zip's saves in their place.
  // Returns the number of save slots imported, or -1 if the picker was cancelled.
  async importZip(context: common.UIAbilityContext): Promise<number> {
    if (SaveStore.transferActive()) throw new Error('正在处理其他存档操作');
    const work = this.cacheDir + '/save-import';
    SaveStore.transferring = true;
    try {
      const options = new picker.DocumentSelectOptions();
      options.maxSelectNumber = 1;
      options.fileSuffixFilters = ['.zip'];
      const uris = await new picker.DocumentViewPicker(context).select(options);
      if (uris.length === 0 || !this.canImport()) return -1;
      SaveStore.remove(work);
      SaveStore.ensureDir(work);
      const zip = work + '/in.zip';
      SaveStore.copyDocument(uris[0], zip, fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
      const unpacked = work + '/unpacked';
      SaveStore.ensureDir(unpacked);
      await zlib.decompressFile(zip, unpacked);
      const all = SaveStore.files(unpacked).filter((p: string) => !SaveStore.junk(p));
      for (const p of all) {
        if (fs.lstatSync(unpacked + '/' + p).isSymbolicLink()) throw new Error('压缩包里有链接文件：' + p);
      }
      const root = SaveStore.pickRoot(unpacked, all, SaveStore.exportName(uris[0]));
      const chosen: string[] = [];
      let total = 0;
      const layoutKnown = GameProfile.saveSlot.length > 0;
      for (const p of all) {
        if (!p.startsWith(root)) continue;
        const rel = p.substring(root.length);
        const size = fs.statSync(unpacked + '/' + p).size;
        const known = !layoutKnown || /\.(sav|dat|jpg|jpeg|bin)$/i.test(rel) || new RegExp('^' + GameProfile.saveSlot + '$').test(rel) ||
          GameProfile.saveMarkers.indexOf(rel.substring(rel.lastIndexOf('/') + 1)) >= 0;
        const limit = known ? MAX_KNOWN_FILE : MAX_OTHER_FILE;
        if (size > limit) throw new Error('文件太大，不像存档：' + rel);
        total += size;
        chosen.push(rel);
        if (chosen.length > MAX_FILES) throw new Error('文件太多，不像存档');
        if (total > MAX_TOTAL) throw new Error('总大小超过 128 MB，不像存档');
      }
      const source = root.length > 0 ? unpacked + '/' + root.substring(0, root.length - 1) : unpacked;
      const slots = SaveStore.slots(source).length;
      if (!this.canImport()) return -1;
      this.replaceRootWith(source, chosen, 'before-import');
      return slots;
    } finally {
      SaveStore.transferring = false;
      SaveStore.cleanup(work);
    }
  }
}
