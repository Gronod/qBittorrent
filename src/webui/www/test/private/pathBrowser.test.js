/*
 * Bittorrent Client using Qt and libtorrent.
 * Copyright (C) 2026  MiChAeLoKGB
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 * In addition, as a special exception, the copyright holders give permission to
 * link this program with the OpenSSL project's "OpenSSL" library (or with
 * modified versions of it that use the same license as the "OpenSSL" library),
 * and distribute the linked executables. You must obey the GNU General Public
 * License in all respects for all of the code used other than "OpenSSL".  If you
 * modify file(s), you may extend this exception to your version of the file(s),
 * but you are not obligated to do so. If you do not wish to do so, delete this
 * exception statement from your version.
 */

import { afterEach, expect, test, vi } from "vitest";

import "../../private/scripts/pathBrowser.js";

test("Test parsePath() with POSIX paths", () => {
    const parsePath = window.qBittorrent.PathBrowser.parsePath;

    expect(parsePath("/")).toStrictEqual({ root: "/", separator: "/", names: [] });
    expect(parsePath("/data/anime")).toStrictEqual({ root: "/", separator: "/", names: ["data", "anime"] });
    expect(parsePath("/data/anime/")).toStrictEqual({ root: "/", separator: "/", names: ["data", "anime"] });
    expect(parsePath("//data///anime")).toStrictEqual({ root: "/", separator: "/", names: ["data", "anime"] });
    expect(parsePath("/data/./anime/../movies")).toStrictEqual({ root: "/", separator: "/", names: ["data", "movies"] });
    expect(parsePath("/..")).toStrictEqual({ root: "/", separator: "/", names: [] });
    // backslash is a valid character in POSIX names
    expect(parsePath("/data/a\\b")).toStrictEqual({ root: "/", separator: "/", names: ["data", "a\\b"] });

    expect(parsePath("")).toBeNull();
    expect(parsePath("data/anime")).toBeNull();
    expect(parsePath("~/data")).toBeNull();
});

test("Test parsePath() with Windows paths", () => {
    const parsePath = window.qBittorrent.PathBrowser.parsePath;

    expect(parsePath("C:")).toStrictEqual({ root: "C:\\", separator: "\\", names: [] });
    expect(parsePath("c:\\")).toStrictEqual({ root: "C:\\", separator: "\\", names: [] });
    expect(parsePath("C:\\Users\\Downloads\\")).toStrictEqual({ root: "C:\\", separator: "\\", names: ["Users", "Downloads"] });
    expect(parsePath("C:/Users/Downloads")).toStrictEqual({ root: "C:/", separator: "/", names: ["Users", "Downloads"] });
    expect(parsePath("C:\\Users/Downloads")).toStrictEqual({ root: "C:\\", separator: "\\", names: ["Users", "Downloads"] });
    expect(parsePath("\\\\server\\share\\movies")).toStrictEqual({ root: "\\\\server\\share\\", separator: "\\", names: ["movies"] });
    expect(parsePath("\\\\server\\share")).toStrictEqual({ root: "\\\\server\\share\\", separator: "\\", names: [] });

    expect(parsePath("C:Users")).toBeNull();
});

test("Test buildPath()", () => {
    const { parsePath, buildPath } = window.qBittorrent.PathBrowser;

    expect(buildPath(parsePath("/"))).toBe("/");
    expect(buildPath(parsePath("/data/anime/"))).toBe("/data/anime");
    expect(buildPath(parsePath("/data/anime"), 1)).toBe("/data");
    expect(buildPath(parsePath("/data/anime"), 0)).toBe("/");
    expect(buildPath(parsePath("C:\\Users\\Downloads"))).toBe("C:\\Users\\Downloads");
    expect(buildPath(parsePath("C:\\Users\\Downloads"), 0)).toBe("C:\\");
    expect(buildPath(parsePath("\\\\server\\share\\movies"))).toBe("\\\\server\\share\\movies");
});

test("Test relativePath() with POSIX paths", () => {
    const { parsePath, isSameOrDescendant, relativePath } = window.qBittorrent.PathBrowser;
    const root = parsePath("/data/album");

    expect(isSameOrDescendant(parsePath("/data/album"), root)).toBe(true);
    expect(isSameOrDescendant(parsePath("/data/album/disc2/track.flac"), root)).toBe(true);
    expect(isSameOrDescendant(parsePath("/data/album2/track.flac"), root)).toBe(false);
    expect(isSameOrDescendant(parsePath("/data/ALBUM/track.flac"), root)).toBe(false);
    expect(isSameOrDescendant(parsePath("/data"), root)).toBe(false);
    expect(isSameOrDescendant(parsePath("C:/data/album"), root)).toBe(false);

    expect(relativePath(parsePath("/data/album"), root)).toBe("");
    expect(relativePath(parsePath("/data/album/track 1.flac"), root)).toBe("track 1.flac");
    expect(relativePath(parsePath("/data/album/disc2/track 2.flac"), root)).toBe("disc2/track 2.flac");
    expect(relativePath(parsePath("/data/album2/track.flac"), root)).toBeNull();
    expect(relativePath(parsePath("/etc/passwd"), root)).toBeNull();
});

test("Test relativePath() with Windows paths", () => {
    const { parsePath, isSameOrDescendant, relativePath } = window.qBittorrent.PathBrowser;
    const root = parsePath("c:/Users/Shared/Album");

    expect(isSameOrDescendant(parsePath("C:\\users\\shared\\album\\Disc2\\track.flac"), root)).toBe(true);
    expect(relativePath(parsePath("C:\\users\\shared\\album\\Disc2\\track.flac"), root)).toBe("Disc2/track.flac");
    expect(relativePath(parsePath("D:\\Users\\Shared\\Album\\track.flac"), root)).toBeNull();
    expect(relativePath(parsePath("C:\\Users\\Shared\\Album2\\track.flac"), root)).toBeNull();

    expect(relativePath(parsePath("\\\\SERVER\\share\\nested\\file.txt"), parsePath("\\\\server\\share"))).toBe("nested/file.txt");
    expect(relativePath(parsePath("\\\\SERVER\\SHARE\\rootfolder\\Nested\\file.txt"), parsePath("\\\\server\\share\\RootFolder"))).toBe("Nested/file.txt");
});

test("Test filesystem root detection for POSIX, drive, and UNC paths", () => {
    const { parsePath, isFilesystemRoot } = window.qBittorrent.PathBrowser;

    expect(isFilesystemRoot(parsePath("/"))).toBe(true);
    expect(isFilesystemRoot(parsePath("C:"))).toBe(true);
    expect(isFilesystemRoot(parsePath("C:\\"))).toBe(true);
    expect(isFilesystemRoot(parsePath("C:/"))).toBe(true);
    expect(isFilesystemRoot(parsePath("\\\\server\\share"))).toBe(true);
    expect(isFilesystemRoot(parsePath("\\\\server\\share\\folder"))).toBe(false);
    expect(isFilesystemRoot(parsePath("relative/path"))).toBe(false);
});

test("Test selection confirmation requires files and a loaded path", () => {
    const { parsePath, canConfirmSelection } = window.qBittorrent.PathBrowser;

    expect(canConfirmSelection(0, null)).toBe(false);
    expect(canConfirmSelection(1, null)).toBe(false);
    expect(canConfirmSelection(0, parsePath("/data/album"))).toBe(false);
    expect(canConfirmSelection(1, parsePath("/data/album"))).toBe(true);
});

test("Test serializeRelativePath()", () => {
    const serializeRelativePath = window.qBittorrent.PathBrowser.serializeRelativePath;

    expect(serializeRelativePath([])).toBe("");
    expect(serializeRelativePath(["track 1.flac"])).toBe("track 1.flac");
    expect(serializeRelativePath(["disc 2", "track #1 & 'quoted'.flac"])).toBe("disc 2/track #1 & 'quoted'.flac");
    expect(serializeRelativePath([".config", " file.txt"])).toBe(".config/ file.txt");
    expect(serializeRelativePath(["line\nbreak"])).toBe("line\nbreak");
});

test("Test fetchDirectoryContent() includeHidden query", async () => {
    const response = {
        ok: true,
        status: 200,
        json: () => Promise.resolve([])
    };
    const fetchMock = vi.fn(() => Promise.resolve(response));
    vi.stubGlobal("fetch", fetchMock);

    const fetchDirectoryContent = window.qBittorrent.PathBrowser.fetchDirectoryContent;
    await fetchDirectoryContent("/data/album", "all", { includeHidden: true });
    await fetchDirectoryContent("/data/album", "all");

    expect(fetchMock).toHaveBeenCalledTimes(2);
    const hiddenUrl = fetchMock.mock.calls[0][0];
    expect(hiddenUrl.searchParams.get("includeHidden")).toBe("true");
    expect(hiddenUrl.searchParams.get("dirPath")).toBe("/data/album");
    expect(hiddenUrl.searchParams.get("mode")).toBe("all");

    const defaultUrl = fetchMock.mock.calls[1][0];
    expect(defaultUrl.searchParams.has("includeHidden")).toBe(false);
});

afterEach(() => {
    vi.unstubAllGlobals();
});
