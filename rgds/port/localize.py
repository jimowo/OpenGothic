"""Build a local Chinese overlay from the Steam installation and the 2024 translation."""
import argparse
import difflib
import hashlib
import io
import re
import struct
import unicodedata
import zipfile
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "deps/py"))
from PIL import Image, ImageDraw, ImageFont


def symbols(raw):
    """Yield string slots without changing the script bytecode or VM indices."""
    n = struct.unpack_from('<I', raw, 1)[0]
    pos = 5 + n*4
    for _ in range(n):
        name = b''
        if struct.unpack_from('<I', raw, pos)[0]:
            end = raw.index(b'\n', pos+4)
            name = raw[pos+4:end]
            pos = end+1
        else:
            pos += 4
        prop = struct.unpack_from('<I', raw, pos+4)[0]
        count, typ, flags = prop & 4095, (prop >> 12) & 15, prop >> 16
        pos += 28
        if not flags & 4:  # Class members have no inline value.
            if typ == 3:
                for j in range(count):
                    end = raw.index(b'\n', pos)
                    yield name, j, pos, end, raw[pos:end]
                    pos = end+1
            elif typ in (1, 2):
                pos += 4*count
            elif typ in (4, 5, 6, 7):
                pos += 4
        pos += 4
    if pos+4+struct.unpack_from("<I",raw,pos)[0]!=len(raw):
        raise ValueError("Invalid DAT symbol table")


def readmod(z, lang):
    buf = z.read('Data/modvdf/G2A_'+lang+'.mod')
    result = {}
    for i in range(struct.unpack_from('<I',buf,272)[0]):
        name, off, n, flag, _ = struct.unpack_from('<64sIIII', buf, 296+80*i)
        if n and not flag & 0x80000000:
            result[name.strip().decode()] = buf[off:off+n]
    return result


def translations(a, b):
    # Inserted strings shift the compiler-generated identifiers between languages.
    # Match only equal-length runs bounded by unchanged strings.
    matches = {}
    m = difflib.SequenceMatcher(None, a, b, autojunk=False)
    for op, i, j, s, t in m.get_opcodes():
        if op == 'replace' and j-i == t-s:
            for x, y in zip(a[i:j], b[s:t]):
                if not y.isascii():
                    matches.setdefault(x,set()).add(y)
    return matches


def clean(raw):
    # zFont inserts spaces between CJK characters and uses full-width menu separators.
    text = re.sub(r'(?<=[^\x00-\x7f]) +(?=[^\x00-\x7f])', '', raw.decode('utf8'))
    return unicodedata.normalize('NFKC', text).replace('...', '…')


def overrides(filename):
    """Read overrides by original text or voice ID, never by compiler index."""
    data = {}
    for line in Path(__file__).with_name(filename).read_text('utf8').splitlines():
        if not line or line.startswith('# '):
            continue
        key, value = line.split('\t', 1)
        raw = key.encode('cp1252')
        if raw in data or not value:
            raise ValueError(f"Invalid translation in {filename}: {key!r}")
        data[raw] = value.encode('utf8')
    return data


def localize(original, english, chinese):
    pairs = translations([x[-1] for x in symbols(english)], [x[-1] for x in symbols(chinese)])
    mapping = {}
    for key, options in pairs.items():
        if len(options) != 1:
            continue
        value = clean(next(iter(options))).encode()
        # Reject identifiers and broken legacy encodings in the source patch.
        # A voice ID containing ß, for example, must remain byte-for-byte intact.
        if b'_' in key or b'=' in key or not re.search(r'[\u4e00-\u9fff]', value.decode('utf8')):
            continue
        if key.count(b'|') == value.count(b'|') and key.count(b'%') == value.count(b'%'):
            mapping[key] = value
    manual = overrides("zh_hans.tsv")
    mapping.update(manual)
    data = bytearray()
    cursor = count = 0
    for _, _, start, end, raw in symbols(original):
        # The Steam edition pads book lines and signatures with spaces.
        value = manual.get(raw.strip(), mapping.get(raw))
        if value is not None:
            mapping[raw] = value
            data.extend(original[cursor:start])
            data.extend(value)
            cursor = end
            count += 1
    data.extend(original[cursor:])
    if count < 100:
        raise ValueError("Unsupported original game scripts")
    # Verify that every symbol, including its position in the VM, is preserved.
    if [r[:2] for r in symbols(data)] != [r[:2] for r in symbols(original)]:
        raise ValueError("Changed symbol table")
    return bytes(data), count, mapping


def subtitles(original, chinese):
    # Both files are BIN_SAFE archives. Match messages by their voice file
    # and preserve Steam block order, voice IDs and the field-name table.
    fields = re.compile(rb'\x12\x05\0\0\0\x01(..)(.*?)\x12\x06\0\0\0\x01(..)(.*?)\x01\x02\0\[\]', re.S)

    def messages(data):
        for msg in fields.finditer(data):
            if any(int.from_bytes(msg[i], 'little') != len(msg[i+1]) for i in (1, 3)):
                raise ValueError("Invalid subtitle record")
            yield msg

    translated = {m[4].lower(): clean(m[2]).encode() for m in messages(chinese) if m[2]}
    translated.update(overrides("zh_subtitles.tsv"))
    out = bytearray()
    cursor = count = 0
    for msg in messages(original):
        text = translated.get(msg[4].lower())
        if not text:
            if msg[2]:
                raise ValueError(f"Missing subtitle: {msg[4]!r}")
            continue
        out.extend(original[cursor:msg.start(1)])
        out.extend(struct.pack('<H', len(text)))
        out.extend(text)
        cursor = msg.end(2)
        count += 1
    out.extend(original[cursor:])
    if count < 20000:
        raise ValueError("Unexpected version of OU.BIN")
    offset = original.index(b'END\n')+12
    table = struct.unpack_from('<I', original, offset)[0]
    struct.pack_into('<I', out, offset, table+len(out)-len(original))
    print("OU.BIN", count, "matching subtitles")
    return out


def atlas(font_bytes, chars, output):
    font = ImageFont.truetype(io.BytesIO(font_bytes), 26)
    font.set_variation_by_axes([500])
    # Include common characters for save names composed with the device IME.
    chars.update(bytes([row, col]).decode('gb2312')
                 for row in range(0xb0, 0xd8) for col in range(0xa1, 0xff)
                 if row != 0xd7 or col <= 0xf9)
    glyphs = sorted(set(chars) | set(map(chr, range(32, 127))) | set('□…'))
    if len(glyphs) > 8192:
        raise ValueError("Too many glyphs")
    image = Image.new('L', (2048, ((len(glyphs)+63)//64)*32))
    draw = ImageDraw.Draw(image)
    with (output / 'font.bin').open('wb') as dst:
        dst.write(struct.pack('<I', len(glyphs)))
        for i, ch in enumerate(glyphs):
            x, y = (i % 64) * 32, (i // 64) * 32
            advance = round(font.getlength(ch))
            draw.text((x+3, y+1), ch, font=font, fill=255)
            dst.write(struct.pack('<HH', ord(ch), advance))
        dst.write(image.tobytes())


def theme(game, output):
    # Composite the game's own journal, mask and title art at panel resolution.
    textures = {}
    for archive_name, names in (
        ('Textures.vdf', ['LOG_BACK', 'MENU_MASKE', 'BAR_BACK', 'BAR_HEALTH', 'BAR_MANA', 'BAR_MISC']),
        ('Textures_Addon.vdf', ['STARTSCREEN']),
    ):
        with (game / 'Data' / archive_name).open('rb') as archive:
            archive.seek(272)
            count, _, _, _, offset, _ = struct.unpack('<6I', archive.read(24))
            archive.seek(offset or 296)
            for _ in range(count):
                key, pos, size, flags, _ = struct.unpack('<64sIIII', archive.read(80))
                key = key.strip().decode('ascii', 'ignore')
                if key.endswith('.TGA') and key[:-4] in names:
                    cursor = archive.tell()
                    archive.seek(pos)
                    textures[key[:-4]] = Image.open(io.BytesIO(archive.read(size))).convert('RGBA')
                    archive.seek(cursor)

    size = (640, 480)
    resample = Image.Resampling.LANCZOS
    scene = textures['STARTSCREEN'].resize(size, resample)
    frame = textures['LOG_BACK'].resize(size, resample)
    mask = textures['MENU_MASKE'].resize((190, 83), resample)
    panels = []
    for opacity in (58, 127):
        panel = Image.blend(Image.new('RGBA', size, (8, 9, 11, 255)), scene, opacity/255)
        panel.alpha_composite(frame)
        panel.alpha_composite(mask, (21, 14))
        panels.append(panel)
    with (output / 'theme.bin').open('wb') as dst:
        for image in panels + [textures[k] for k in ('BAR_BACK', 'BAR_HEALTH', 'BAR_MANA', 'BAR_MISC')]:
            dst.write(image.tobytes('raw', 'BGRA'))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('game', type=Path)
    parser.add_argument('archive', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    digest = hashlib.sha256(args.archive.read_bytes()).hexdigest()
    if digest != '465eded180b052af2e21ef51f953fcf4ca98efecbd7df2a05b99b7ceeb9496db':
        raise ValueError("Expected Gothic 2 NotR Localized 4.7.2024.1")
    args.output.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(args.archive) as z:
        en, zh = readmod(z, 'en'), readmod(z, 'zh_hans')
        font = readmod(z, 'fonts_utf8')['DEFAULT.TTF']
    compiled = args.game / '_work/Data/Scripts/_compiled'
    saved_strings = {}
    chars = set()
    for filename in ('GOTHIC.DAT', 'MENU.DAT'):
        localized, count, mapping = localize((compiled / filename).read_bytes(), en[filename], zh[filename])
        (args.output / filename).write_bytes(localized)
        print(filename, count, 'translated strings')
        chars.update(c for text in mapping.values() for c in text.decode("utf8"))
        if filename == 'GOTHIC.DAT':
            saved_strings.update(mapping)
    with (args.output / 'strings.bin').open('wb') as dst:
        for key, value in sorted(saved_strings.items()):
            if key and b'\0' not in key and b'\0' not in value:
                dst.write(key+b'\0'+value+b'\0')
    original_ou = compiled.parent / 'content/CUTSCENE/ou.bin'
    (args.output / 'OU.BIN').write_bytes(subtitles(original_ou.read_bytes(), zh['OU.BIN']))
    for data in zh.values():
        for raw in re.findall(rb'[\xe2-\xef][\x80-\xbf]{2}', data):
            chars.update(raw.decode('utf8'))
    chars.update(''.join(chr(i) for i in range(0x3000, 0x303f)))
    chars.update(''.join(chr(i) for i in range(0xff01, 0xff60)))
    for source in [*Path(__file__).parent.glob('*.cpp'), *Path(__file__).parent.glob('zh_*.tsv'),
                   Path(__file__).resolve().parents[2] / 'common/mainwindow.cpp',
                   Path(__file__).resolve().parents[2] / 'common/ui/gamemenu.cpp']:
        chars.update(c for c in source.read_text('utf8') if ord(c) > 127)
    atlas(font, chars, args.output)
    theme(args.game, args.output)


if __name__ == '__main__':
    main()
