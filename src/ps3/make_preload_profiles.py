"""Build the PS3's preload lists from the converted game data and recorded first draws."""

import argparse
import re
import struct
import sys
from collections import Counter
from functools import lru_cache
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "cuphead360" / "tools"))
from chob import PPtr, load


START_FRAMES = 120
# ps3_textures.c's limit and PRELOAD_PAGES: a scene's own art stays in local memory from its load on.
START_BYTES = 160 * 1024 * 1024
TOTAL_PAGES = 192
MAX_TEXTURE = 4 * 1024 * 1024
CLIP_COUNT = 4
KEY = re.compile(r"[A-Za-z0-9_.-]{1,254}")
CROP = re.compile(r"_c\d+$")
# The loading screen's own page: the engine asks for it, and a scene's list would let it go at the next scene.
LOADING_ART = "_scene_loader_hourglass_"


def texture_size(path):
    with path.open("rb") as tex:
        header = tex.read(28)
    if len(header) == 28 and header[:4] == b"CTX1":
        size = struct.unpack_from("<I", header, 24)[0]
        if 0 < size <= MAX_TEXTURE and size + 28 == path.stat().st_size:
            return size
    return 0


class SceneAssets:
    def __init__(self, data):
        self.root = data / "objects"
        self.objects = {}
        self.audio = {p.stem for p in (data / "audio").glob("*.ogg") if KEY.fullmatch(p.stem)}
        self.textures = {p.stem: p for p in (data / "ctex").glob("*.ctx") if KEY.fullmatch(p.stem)}
        self.atlas_pages = {}
        for key in sorted(self.textures):
            if "_CAB-" in key and not CROP.search(key):
                self.atlas_pages.setdefault(key.rsplit("_", 1)[0], []).append(key)
        for path in self.root.rglob("*.chob"):
            self.objects.setdefault(path.stem.casefold(), []).append(path.relative_to(self.root))

    @lru_cache(maxsize=48)
    def object_file(self, path):
        return load(self.root / path)

    def resolve(self, owner, ptr):
        if not isinstance(ptr, PPtr) or not ptr.path:
            return None
        path = owner
        if ptr.file:
            externals = self.object_file(owner).externals
            if not 0 < ptr.file <= len(externals):
                return None
            name = Path(externals[ptr.file - 1].replace("\\", "/")).name.casefold()
            relatives = self.objects.get(name, ())
            if len(relatives) != 1:
                return None
            path, = relatives
        obj = self.object_file(path).objects.get(ptr.path)
        if obj is not None:
            return path, ptr.path, obj
        return None

    @staticmethod
    def asset_key(path, path_id):
        return path.with_suffix("").as_posix().replace("/", "_") + f"_{path_id}"

    @staticmethod
    def render_key(value):
        guid, local_id = value
        return *(guid[f"data[{n}]"] for n in range(4)), local_id

    @lru_cache(maxsize=64)
    def atlas_textures(self, tag):
        out = {}
        for path in (self.root / "bundles" / ("atlas_" + tag.casefold())).glob("*.chob"):
            path = path.relative_to(self.root)
            for _, kind, tree in self.object_file(path).objects.values():
                if kind != "SpriteAtlas" or tree.get("m_Tag", "").casefold() != tag.casefold():
                    continue
                for key, entry in tree.get("m_RenderDataMap", []):
                    target = self.resolve(path, entry.get("texture"))
                    if target:
                        out[self.render_key(key)] = self.asset_key(*target[:2])
        return out

    def sprite_texture(self, sprite):
        path, _, (_, kind, tree) = sprite
        if kind != "Sprite":
            return None
        target = self.resolve(path, tree.get("m_RD", {}).get("texture"))
        if target:
            return self.asset_key(*target[:2])
        if tree.get("m_RenderDataKey"):
            key = self.render_key(tree["m_RenderDataKey"])
            for tag in tree.get("m_AtlasTags", []):
                result = self.atlas_textures(tag).get(key)
                if result:
                    return result
        return None

    def scene_candidates(self, number):
        path = Path(f"level{number}.chob")
        textures, audio = Counter(), Counter()
        for _, kind, tree in self.object_file(path).objects.values():
            if not tree.get("m_Enabled", True):
                continue
            owner = self.resolve(path, tree.get("m_GameObject"))
            if owner and not owner[2][2].get("m_IsActive", True):
                continue
            sprite = self.resolve(path, tree.get("m_Sprite"))
            if sprite:
                key = self.sprite_texture(sprite)
                if key in self.textures:
                    textures[key] += 1
            if kind == "AudioSource" and tree.get("m_PlayOnAwake"):
                clip = self.resolve(path, tree.get("m_audioClip"))
                if clip and clip[2][1] == "AudioClip":
                    key = self.asset_key(*clip[:2])
                    if key in self.audio:
                        audio[key] += 1
        return textures, audio


def read_keys(path):
    return path.read_text(encoding="ascii").splitlines() if path.is_file() else []


def learned_pages(assets, scene, sources):
    """Each page's first drawn frame, and whether that is a guess: the older lists name sprite pages cut from another
    installation's atlas pages, so for those it is every page of the atlas."""
    earliest = {}
    for source in sources:
        for line in read_keys(source / (scene + ".txt")):
            frame, sep, key = line.partition(" ")
            if sep and frame.isdecimal():
                # This PS3 data uses the uncropped atlas pages at draw time.
                raw = CROP.sub("", key)
                if LOADING_ART in raw:
                    continue
                guess = raw not in assets.textures
                for page in assets.atlas_pages.get(raw.rsplit("_", 1)[0], ()) if guess else [raw]:
                    first = (int(frame), guess)
                    earliest[page] = min(first, earliest.get(page, first))
    return earliest


def numbered(items):
    return sorted(items, key=lambda key: (-items[key], key))


def build_profiles(data, target, traces):
    assets = SceneAssets(data)
    scenes = next(tree["scenes"] for _, kind, tree in assets.object_file(Path("globalgamemanagers.chob")).objects.values()
                  if kind == "BuildSettings")
    tracks = dict(line.split() for line in read_keys(HERE / "scene-music.txt") if line and not line.startswith("#"))
    unknown = set(tracks) - {Path(scene).stem for scene in scenes}
    if unknown:
        raise ValueError(f"Music mappings reference unknown scenes: {sorted(unknown)}")
    target.mkdir(parents=True, exist_ok=True)
    intro = set(read_keys(HERE / "intro-textures.txt"))
    summary = []
    for index, path in enumerate(scenes):
        scene = Path(path).stem
        if scene == "scene_load_helper":
            continue
        name = f"level{index}"
        manual = read_keys(HERE / (name + "-textures.txt"))
        quiet = read_keys(HERE / (name + "-audio.txt"))
        static, awake = assets.scene_candidates(index)
        learned = learned_pages(assets, scene, traces)
        # Ms. Chalice's pages last: only some players use her.
        ordered = sorted(learned, key=lambda key: ("_atlas_chalice_" in key, learned[key], key))
        early = [key for key in ordered if learned[key][0] < START_FRAMES]
        if scene.startswith("scene_level_"):
            # The local art takes precedence over the title and map pages that appear in old sweeps.
            early = numbered(static) + early
        elif not early:
            early = numbered(static)
        if not early and not manual and scene != "scene_start":
            early = sorted(key for key in assets.textures if key.startswith(f"sharedassets{index}.assets_"))
        if scene == "scene_title":
            early = [key for key in early if key not in intro]
            ordered = [key for key in ordered if key not in intro]
        first, late, total = [], [], 0
        # Explicit lists have verified first appearances: they go first. What doesn't fit is read ahead of its frame.
        for key in dict.fromkeys((manual or early) + ordered):
            if key in manual and key not in assets.textures:
                raise ValueError(f"{scene}: missing explicit texture {key}")
            size = texture_size(assets.textures[key])
            if size and total + size <= START_BYTES:
                first.append(key)
                total += size
            elif key in manual:
                raise ValueError(f"{scene}: explicit texture exceeds the loading budget: {key}")
            elif size:
                late.append(f"{max(learned.get(key, (0,))[0], START_FRAMES)} {key}")
        if len(first) + len(late) > TOTAL_PAGES:
            raise ValueError(f"{scene}: {len(first) + len(late)} pages, the console keeps {TOTAL_PAGES}")
        music = sorted(key for key in assets.audio if scene in tracks and key.startswith("bundles_music_" + tracks[scene] + "_CAB-"))
        if scene in tracks and len(music) != 1:
            raise ValueError(f"{scene}: soundtrack mapping matched {len(music)} files: {tracks[scene]}")
        clips = list(dict.fromkeys(quiet or music + numbered(awake)))[:CLIP_COUNT]
        if any(key not in assets.audio for key in clips):
            raise ValueError(f"{scene}: missing explicit audio clip")
        for kind, lines in (("textures", first + late), ("audio", clips)):
            if lines:
                (target / f"{name}-{kind}.txt").write_text("\n".join(lines) + "\n", encoding="ascii", newline="\n")
        summary.append((index, scene, len(first), total >> 20, len(late), len(clips)))
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("data", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    sources = [args.data / "learned", HERE.parent / "cuphead360" / "console" / "learned", HERE.parent.parent / "learned"]
    profiles = build_profiles(args.data, args.out, sources)
    for number, scene, first, size, late, audio in profiles:
        print(f"{number:2} {scene:48} {first:3} loading textures ({size:3} MB)  {late:2} later textures  {audio} audio")


if __name__ == "__main__":
    main()
