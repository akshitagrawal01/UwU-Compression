"""Pillow plugin: importing this module lets Pillow open and save .uwu files.

    import uwu_codec.pillow_plugin
    im = Image.open("photo.uwu")
    im.save("copy.uwu", q=12)                    # lossy; smaller q = better quality and larger file
    im.save("copy.uwu", lossless=True)
    im.save("anim.uwu", save_all=True, append_images=[...], duration=100, loop=0)

Other options of save(): preset, tune, threads, tile, preview (see uwu_codec.encode), icc_profile, exif, xmp.
Transparency, colour profile, EXIF and XMP are kept. Colour pictures with more than 8 bits per sample open
as 8 bits, because Pillow has no such modes; gray ones open as "I;16".
"""
import numpy as np
from PIL import Image, ImageFile, ImageSequence

from . import codec_cpp

SIGNATURE = b"UWU1"
_MODES = {1: "L", 2: "LA", 3: "RGB", 4: "RGBA"}


class UwuImageFile(ImageFile.ImageFile):
    format = "UWU"
    format_description = "UwU image"

    def _open(self):
        self._blob = self.fp.read()
        try:
            info = codec_cpp.info(self._blob)
        except ValueError as err:
            raise SyntaxError(str(err)) from err
        self._size = info["width"], info["height"]
        deep = info["bit_depth"] > 8
        self._mode = "I;16" if deep and info["channels"] == 1 else _MODES[info["channels"]]
        self.n_frames = info["frame_count"]
        self.is_animated = self.n_frames > 1
        if deep:
            self.info["bit_depth"] = info["bit_depth"]
        if self.is_animated:
            self.info["loop"] = info["loop_count"]
            self.info["duration"] = info["duration_ms"]
        for flag, name, key in (("has_icc", "iccp", "icc_profile"), ("has_exif", "exif", "exif"),
                                ("has_xmp", "xmp ", "xmp")):
            if info[flag]:
                self.info[key] = codec_cpp.get_chunk(self._blob, name)
        if "exif" in self.info:
            self.info["exif"] = b"Exif\0\0" + self.info["exif"]
        self._frame = 0
        self._loaded = -1       # frame whose pixels are in self.im
        self._player = None     # gives the frames in order; decoding starts again from the first one to go back
        self._played = -1       # last frame that the player gave

    def seek(self, frame):
        if self._seek_check(frame):
            self._frame = frame

    def tell(self):
        return self._frame

    def load(self):
        if self._loaded != self._frame:
            try:
                self._decode()
            except ValueError as err:
                raise OSError(f"cannot decode this .uwu file: {err}") from err
            self._loaded = self._frame
        return super().load()

    def _decode(self):
        # Pillow has already checked the size against Image.MAX_IMAGE_PIXELS.
        if self.is_animated:
            if self._player is None or self._played >= self._frame:
                self._player, self._played = codec_cpp.frames(self._blob), -1
            while self._played < self._frame:
                array, self.info["duration"] = next(self._player)
                self._played += 1
        else:
            array = codec_cpp.decode(self._blob, eight_bit=self.mode != "I;16")
        if array.ndim == 3 and array.shape[2] != len(self.getbands()):
            raise ValueError("unexpected number of channels")
        self.im = Image.fromarray(array).im


def _prepare(im, mode=None):
    """The picture in a mode that the codec can store."""
    if mode is None:
        if im.mode in ("L", "LA", "RGB", "RGBA", "I;16"):
            return im
        if im.mode == "1":
            mode = "L"
        else:
            mode = "RGBA" if im.has_transparency_data else "RGB"
    return im if im.mode == mode else im.convert(mode)


def _save(im, fp, filename, save_all=False):
    options = dict(im.encoderinfo)
    if "quality" in options:
        raise ValueError("use q=... for .uwu files (smaller = better, default 12) or lossless=True")
    kw = {k: options[k] for k in ("q", "lossless", "preset", "tune", "threads", "tile", "preview") if k in options}
    exif = options.get("exif", im.info.get("exif"))
    if isinstance(exif, Image.Exif):
        exif = exif.tobytes()
    if exif and exif.startswith(b"Exif\0\0"):
        exif = exif[6:]
    kw.update(icc=options.get("icc_profile", im.info.get("icc_profile")), exif=exif,
              xmp=options.get("xmp", im.info.get("xmp")))
    if isinstance(kw["xmp"], str):
        kw["xmp"] = kw["xmp"].encode()

    extra = list(options.get("append_images", ()))
    if save_all and (extra or getattr(im, "n_frames", 1) > 1):
        frames, durations = [], []
        for source in [im, *extra]:
            for frame in ImageSequence.Iterator(source):
                frame.load()
                frames.append(np.asarray(_prepare(frame, "RGBA")))
                durations.append(frame.info.get("duration", 100))
        if all((f[:, :, 3] == 255).all() for f in frames):
            frames = [f[:, :, :3] for f in frames]
        kw.pop("tile", None)
        blob = codec_cpp.encode_animation(frames, options.get("duration", durations),
                                          options.get("loop", im.info.get("loop", 0)), **kw)
    else:
        prepared = _prepare(im)
        if prepared.mode[:1] != im.mode[:1] and im.mode in ("CMYK", "LAB", "YCbCr", "HSV"):
            kw["icc"] = None  # the profile described the old colours
        if prepared.mode == "I;16":
            kw["bit_depth"] = 16
        blob = codec_cpp.encode(np.asarray(prepared), **kw)
    fp.write(blob)


def _save_all(im, fp, filename):
    _save(im, fp, filename, save_all=True)


Image.register_open(UwuImageFile.format, UwuImageFile, lambda prefix: prefix.startswith(SIGNATURE))
Image.register_save(UwuImageFile.format, _save)
Image.register_save_all(UwuImageFile.format, _save_all)
Image.register_extension(UwuImageFile.format, ".uwu")
Image.register_mime(UwuImageFile.format, "image/x-uwu")
