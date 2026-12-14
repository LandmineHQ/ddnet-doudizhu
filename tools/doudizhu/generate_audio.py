#!/usr/bin/env python3
"""Render the Dou Dizhu sound set into `data/sounds/doudizhu/*.opus`.

Why this exists
---------------
The DDNet client has no synthesizer: `CSound` plays decoded PCM samples and the
only way to get a sound into a running client without shipping a custom client
is a `MAPITEMTYPE_SOUND` item embedded in the map (`CMapSounds::OnMapLoad` ->
`LoadOpusFromMem`). A real time MIDI performance is therefore not available, and
neither is pitch shifting or per-voice control. Everything the table plays has to
exist as an Ogg Opus file before the map is generated.

This script is the only producer of those files. It renders a small score with
physical models of the instruments the table is supposed to sound like (plucked
strings, wooden percussion, a bronze chime, a silk pad) and encodes the result
with the libopus that the repository already bundles in `ddnet-libs/opus`. No
external tool (ffmpeg, sox, opusenc) is needed, and the output is checked by
decoding it again with libopusfile, so a broken file fails here instead of
silently sounding wrong in the client.

Musical design
--------------
* D major pentatonic (D E F# A B) with B minor as the relative centre. Every
  event cue is written in the same scale, so a click or a fanfare lands on a
  chord tone of any background track instead of clashing with it.
* Three background tracks, one per room group: a calm room for the skin and code
  rooms, a lounge for the lobby, and a faster dance for the table. Each is
  rendered as an exact number of samples and wrapped, so the loop has no seam
  and no click.
* 25 event cues: a button click is a dry wooden tick, a card play is felt on
  cloth, a bomb is a drum plus a bronze chime, and the result fanfares are the
  only place where the full ensemble plays at once.
* The three background tracks are a remix: plucked strings and wooden
  percussion keep the folk colour, while an electronic lead, an octave bouncing
  synth bass, off beat chord chops, a sidechain pumped pad and a dance drum kit
  carry the tempo. Every synth voice is additive and band limited, so nothing
  aliases however high the line is written, and each loop has an A section and a
  lifted B section instead of restating one bar for half a minute.
* Each room also has a second arrangement in the classic General MIDI palette:
  piano, pizzicato strings, marimba, brass, accordion, an upright bass and a
  light acoustic kit. Those six loops are the same length family as the remixes
  and rotate against them through the map's sound envelopes, so the room music
  changes every 45 seconds without the server sending anything.

Usage:
    python tools/doudizhu/generate_audio.py
    python tools/doudizhu/generate_audio.py --out-dir /tmp/sounds --verbose

The script is deterministic: every random choice (noise excitation, humanized
velocities and positions) is drawn from a seeded PCG64 stream, so two runs on the
same machine produce byte identical files and the map hash stays stable.
"""

from __future__ import annotations

import argparse
import ctypes
import math
import pathlib
import platform
import struct
import sys

import numpy as np
from scipy.signal import butter, fftconvolve, lfilter

# The manifest lives in the map generator: it writes one sound item per entry
# and this script names its files after the same list.
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import make_map  # noqa: E402

RATE = 48000
FRAME = 960  # 20 ms, the frame size libopus is happiest with
APPLICATION_AUDIO = 2049

# libopus request codes, from opus_defines.h.
OPUS_SET_BITRATE_REQUEST = 4002
OPUS_SET_VBR_REQUEST = 4006
OPUS_SET_COMPLEXITY_REQUEST = 4010
OPUS_GET_LOOKAHEAD_REQUEST = 4027
OPUS_SET_SIGNAL_REQUEST = 4024
OPUS_SIGNAL_MUSIC = 3002

# libopusfile error code for "everything is fine".
OPUS_OK = 0

ROOT = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_OUT_DIR = ROOT / "data" / "sounds" / "doudizhu"


# ---------------------------------------------------------------------------
# Ogg Opus container
# ---------------------------------------------------------------------------

_CRC_POLY = 0x04C11DB7
_CRC_TABLE: list[int] = []
for _i in range(256):
	_r = _i << 24
	for _ in range(8):
		_r = ((_r << 1) ^ _CRC_POLY) if (_r & 0x80000000) else (_r << 1)
		_r &= 0xFFFFFFFF
	_CRC_TABLE.append(_r)


def ogg_crc(data: bytes) -> int:
	"""CRC-32 of RFC 3533: polynomial 0x04C11DB7, MSB first, no final xor."""
	crc = 0
	for byte in data:
		crc = ((crc << 8) & 0xFFFFFFFF) ^ _CRC_TABLE[((crc >> 24) & 0xFF) ^ byte]
	return crc


def ogg_page(segments: list[bytes], granule: int, serial: int, sequence: int, header_type: int) -> bytes:
	"""One Ogg page. A packet longer than 255 bytes is split into 255 byte lacing."""
	lacing = bytearray()
	body = bytearray()
	for segment in segments:
		remaining = len(segment)
		while remaining >= 255:
			lacing.append(255)
			remaining -= 255
		lacing.append(remaining)
		body += segment

	header = bytearray(b"OggS")
	header.append(0)  # stream structure version
	header.append(header_type)  # 0x02 bos, 0x04 eos
	header += struct.pack("<q", granule)
	header += struct.pack("<I", serial)
	header += struct.pack("<I", sequence)
	header += b"\x00\x00\x00\x00"  # checksum placeholder
	header.append(len(lacing))
	header += lacing
	page = bytes(header) + bytes(body)
	crc = ogg_crc(page)
	return page[:22] + struct.pack("<I", crc) + page[26:]


def opus_head(channels: int, pre_skip: int) -> bytes:
	"""OpusHead, RFC 7845 section 5.1. Input sample rate 48000, zero gain, mono/stereo."""
	return (
		b"OpusHead"
		+ struct.pack("<BBH", 1, channels, pre_skip)
		+ struct.pack("<I", RATE)
		+ struct.pack("<hB", 0, 0)
	)


def opus_tags(comments: list[bytes]) -> bytes:
	"""OpusTags. The client reads `LOOP_START=<frame>` from here (sound.cpp)."""
	vendor = b"ddnet-doudizhu generate_audio.py"
	out = bytearray(b"OpusTags")
	out += struct.pack("<I", len(vendor)) + vendor
	out += struct.pack("<I", len(comments))
	for comment in comments:
		out += struct.pack("<I", len(comment)) + comment
	return bytes(out)


class OpusToolkit:
	"""libopus for encoding and libopusfile for the decode check.

	The repository ships static libraries for Linux and macOS and import
	libraries plus DLLs for Windows under `ddnet-libs/opus`. Only the DLLs can be
	loaded at run time, so this class is Windows only by construction; the
	generated files are committed, and a build never re-renders them.
	"""

	def __init__(self) -> None:
		lib_dir = self._lib_dir()
		self._opus = ctypes.CDLL(str(lib_dir / self._dll_name("opus")))
		self._opusfile = ctypes.CDLL(str(lib_dir / self._dll_name("opusfile")))

		self._opus.opus_encoder_create.restype = ctypes.c_void_p
		self._opus.opus_encoder_create.argtypes = [
			ctypes.c_int32,
			ctypes.c_int,
			ctypes.c_int,
			ctypes.POINTER(ctypes.c_int),
		]
		self._opus.opus_encode.argtypes = [
			ctypes.c_void_p,
			ctypes.POINTER(ctypes.c_int16),
			ctypes.c_int,
			ctypes.POINTER(ctypes.c_ubyte),
			ctypes.c_int32,
		]
		self._opus.opus_encode.restype = ctypes.c_int32
		# Variadic: only the encoder handle has a fixed type, the request and its
		# arguments follow it.
		self._opus.opus_encoder_ctl.restype = ctypes.c_int
		self._opus.opus_encoder_ctl.argtypes = [ctypes.c_void_p]
		self._opus.opus_encoder_destroy.argtypes = [ctypes.c_void_p]
		self._opus.opus_get_version_string.restype = ctypes.c_char_p

		self._opusfile.op_open_memory.restype = ctypes.c_void_p
		self._opusfile.op_open_memory.argtypes = [
			ctypes.POINTER(ctypes.c_ubyte),
			ctypes.c_size_t,
			ctypes.POINTER(ctypes.c_int),
		]
		self._opusfile.op_channel_count.argtypes = [ctypes.c_void_p, ctypes.c_int]
		self._opusfile.op_pcm_total.argtypes = [ctypes.c_void_p, ctypes.c_int]
		self._opusfile.op_pcm_total.restype = ctypes.c_int64
		self._opusfile.op_read.argtypes = [
			ctypes.c_void_p,
			ctypes.POINTER(ctypes.c_int16),
			ctypes.c_int,
			ctypes.POINTER(ctypes.c_int),
		]
		self._opusfile.op_free.argtypes = [ctypes.c_void_p]

	@property
	def version(self) -> str:
		return self._opus.opus_get_version_string().decode()

	@staticmethod
	def _lib_dir() -> pathlib.Path:
		lib_dir = ROOT / "ddnet-libs" / "opus" / "windows" / "lib64"
		if not lib_dir.is_dir():
			raise SystemExit(
				"libopus is not available at "
				f"{lib_dir}. The sound files are committed to the repository; "
				"re-rendering them is only possible where the bundled Windows "
				"DLLs exist."
			)
		return lib_dir

	@staticmethod
	def _dll_name(stem: str) -> str:
		if platform.system() != "Windows":
			raise SystemExit("only the Windows libopus DLLs can be loaded at run time")
		return f"lib{stem}.dll"

	def encode(self, pcm: np.ndarray, channels: int, bitrate: int, comments: list[bytes]) -> bytes:
		"""Encode float `pcm` (shape (frames, channels), range -1..1) to Ogg Opus."""
		error = ctypes.c_int(0)
		encoder = self._opus.opus_encoder_create(RATE, channels, APPLICATION_AUDIO, ctypes.byref(error))
		if not encoder or error.value != OPUS_OK:
			raise SystemExit(f"opus_encoder_create failed: {error.value}")
		try:
			for request, value in (
				(OPUS_SET_BITRATE_REQUEST, bitrate),
				(OPUS_SET_COMPLEXITY_REQUEST, 10),
				(OPUS_SET_VBR_REQUEST, 1),
				(OPUS_SET_SIGNAL_REQUEST, OPUS_SIGNAL_MUSIC),
			):
				result = self._opus.opus_encoder_ctl(encoder, ctypes.c_int(request), ctypes.c_int(value))
				if result != OPUS_OK:
					raise SystemExit(f"opus_encoder_ctl({request}) failed: {result}")

			lookahead = ctypes.c_int(0)
			result = self._opus.opus_encoder_ctl(encoder, ctypes.c_int(OPUS_GET_LOOKAHEAD_REQUEST), ctypes.byref(lookahead))
			if result != OPUS_OK:
				raise SystemExit(f"opus_encoder_ctl(OPUS_GET_LOOKAHEAD) failed: {result}")
			pre_skip = lookahead.value

			num_samples = pcm.shape[0]
			interleaved = np.ascontiguousarray((np.clip(pcm, -1.0, 1.0) * 32767.0).astype(np.int16))
			flat = interleaved.reshape(-1)

			# libopus needs whole frames. The tail is filled by repeating the last
			# frame of real signal, and the final granule position then trims the
			# decoder back to exactly num_samples, so the loop length is exact.
			padded = num_samples + 2 * FRAME
			padded -= padded % FRAME
			buffer = np.zeros(padded * channels, dtype=np.int16)
			buffer[: flat.size] = flat
			tail_start = (num_samples // FRAME) * FRAME
			if tail_start < num_samples:
				repeated = min(padded - num_samples, num_samples - tail_start)
				buffer[flat.size : flat.size + repeated * channels] = flat[tail_start * channels : (tail_start + repeated) * channels]

			packets: list[bytes] = []
			out = (ctypes.c_ubyte * 8000)()
			for offset in range(0, padded, FRAME):
				# `buffer.ctypes` is a numpy `_ctypes` helper that byref() cannot
				# take, so the address arithmetic is done on `data` and cast back to
				# a short pointer at the frame boundary.
				chunk = ctypes.cast(
					ctypes.c_void_p(buffer.ctypes.data + offset * channels * 2),
					ctypes.POINTER(ctypes.c_int16),
				)
				size = self._opus.opus_encode(encoder, chunk, FRAME, out, 8000)
				if size <= 0:
					raise SystemExit(f"opus_encode failed: {size}")
				packets.append(bytes(out[:size]))
		finally:
			self._opus.opus_encoder_destroy(encoder)

		serial = 0x0D0D2C1E
		stream = bytearray()
		stream += ogg_page([opus_head(channels, pre_skip)], 0, serial, 0, 0x02)
		stream += ogg_page([opus_tags(comments)], 0, serial, 1, 0x00)
		granule = 0
		for index, packet in enumerate(packets):
			last = index == len(packets) - 1
			granule = pre_skip + num_samples if last else granule + FRAME
			stream += ogg_page([packet], granule, serial, 2 + index, 0x04 if last else 0x00)
		return bytes(stream)

	def verify(self, blob: bytes, name: str, channels: int, num_samples: int) -> tuple[int, int]:
		"""Decode `blob` again and return (decoded frames, peak sample)."""
		error = ctypes.c_int(0)
		source = (ctypes.c_ubyte * len(blob)).from_buffer_copy(blob)
		handle = self._opusfile.op_open_memory(source, len(blob), ctypes.byref(error))
		if not handle:
			raise SystemExit(f"{name}: op_open_memory failed with error {error.value}")
		try:
			got_channels = self._opusfile.op_channel_count(handle, -1)
			total = self._opusfile.op_pcm_total(handle, -1)
			if got_channels != channels:
				raise SystemExit(f"{name}: {got_channels} channels, expected {channels}")
			if total != num_samples:
				raise SystemExit(f"{name}: {total} frames, expected {num_samples}")
			pcm = (ctypes.c_int16 * (total * got_channels))()
			position = 0
			while position < total:
				link = ctypes.c_int(0)
				chunk = ctypes.cast(
					ctypes.byref(pcm, position * got_channels * 2),
					ctypes.POINTER(ctypes.c_int16),
				)
				read = self._opusfile.op_read(handle, chunk, total - position, ctypes.byref(link))
				if read <= 0:
					break
				position += read
		finally:
			self._opusfile.op_free(handle)

		if position < total - FRAME:
			raise SystemExit(f"{name}: only {position} of {total} frames decoded")
		peak = int(np.max(np.abs(np.frombuffer(pcm, dtype=np.int16, count=position * got_channels)))) if position else 0
		if peak <= 0:
			raise SystemExit(f"{name}: decoded to silence")
		return position, peak


# ---------------------------------------------------------------------------
# Instruments
#
# Each model follows the same idea: the sound of a struck or plucked body is a
# sum of damped modes. The partial frequency, amplitude and decay time are what
# make one body a wooden block and another a bronze bell, so the differences
# below are physical rather than arbitrary filter settings.
# ---------------------------------------------------------------------------


def midi_hz(note: int) -> float:
	return 440.0 * 2.0 ** ((note - 69) / 12.0)


_NOTE_OFFSETS = {
	"C": 0,
	"C#": 1,
	"Db": 1,
	"D": 2,
	"D#": 3,
	"Eb": 3,
	"E": 4,
	"F": 5,
	"F#": 6,
	"Gb": 6,
	"G": 7,
	"G#": 8,
	"Ab": 8,
	"A": 9,
	"A#": 10,
	"Bb": 10,
	"B": 11,
}


def note_number(name: str) -> int:
	"""`D5`, `F#4`, `Bb3` to a MIDI note number."""
	index = 2 if len(name) > 2 and name[1] in "#b" else 1
	letter = name[:index]
	octave = int(name[index:])
	return 12 * (octave + 1) + _NOTE_OFFSETS[letter]


def _attack(n: int, seconds: float) -> np.ndarray:
	length = max(1, int(seconds * RATE))
	ramp = 0.5 - 0.5 * np.cos(np.linspace(0.0, math.pi, min(length, n)))
	envelope = np.ones(n)
	envelope[: ramp.size] = ramp
	return envelope


def _release(n: int, seconds: float) -> np.ndarray:
	length = min(n, max(1, int(seconds * RATE)))
	envelope = np.ones(n)
	envelope[-length:] = np.linspace(1.0, 0.0, length) ** 1.6
	return envelope


def pluck(
	freq: float,
	seconds: float,
	velocity: float,
	*,
	partials: int = 16,
	inharmonicity: float = 2.6e-4,
	decay: float = 1.5,
	brightness: float = 1.0,
	pick: float = 0.19,
	pick_noise: float = 0.05,
	seed: int = 0,
) -> np.ndarray:
	"""A plucked string: guzheng, pipa and nylon guitar all come out of this.

	`pick` is the plucking point as a fraction of the string length. A string
	plucked at 1/5 of its length cannot sound the 5th harmonic, which is exactly
	the hollow, slightly nasal colour a guzheng has near the bridge.
	"""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	out = np.zeros(n)

	# The pick stroke stretches the string, so the fundamental starts a little
	# sharp and settles within the first few tens of milliseconds.
	scoop = 0.0045 * np.exp(-t / 0.020)
	phase = 2.0 * math.pi * np.cumsum(freq * (1.0 + scoop)) / RATE

	pick_shape = max(abs(math.sin(math.pi * pick)), 1e-3)
	for k in range(1, partials + 1):
		fk = freq * k * math.sqrt(1.0 + inharmonicity * k * k)
		if fk > 0.45 * RATE:
			break
		amplitude = (1.0 / k**1.05) * abs(math.sin(math.pi * k * pick)) / pick_shape
		amplitude *= brightness ** (0.15 * (k - 1))
		if amplitude < 1e-4:
			continue
		tau = decay / (1.0 + 0.55 * (k - 1) ** 1.25)
		envelope = np.exp(-t / tau)
		if k == 1:
			out += amplitude * envelope * np.sin(phase)
		else:
			out += amplitude * envelope * np.sin(2.0 * math.pi * fk * t + k * 0.7)

	# A short noise transient is the pick touching the string; without it the
	# attack reads as a synthetic beep.
	if pick_noise > 0.0:
		rng = np.random.default_rng(seed)
		length = max(1, int(0.006 * RATE))
		burst = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0018 * RATE))
		b, a = butter(2, [1800.0 / (RATE / 2), 9000.0 / (RATE / 2)], btype="band")
		burst = lfilter(b, a, burst)
		# Scaled to the body so the transient stays a colour of the pluck and not
		# a separate click, whatever level the partials happen to reach.
		level = float(np.max(np.abs(out))) if np.max(np.abs(out)) > 0 else 1.0
		out[:length] += pick_noise * level * burst / max(float(np.max(np.abs(burst))), 1e-9)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0015) * _release(n, 0.03)


def bass(freq: float, seconds: float, velocity: float, *, seed: int = 0) -> np.ndarray:
	"""A warm plucked bass with a wooden body, for the low end of every track."""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	out = np.zeros(n)
	for k in range(1, 10):
		fk = freq * k * math.sqrt(1.0 + 4.0e-4 * k * k)
		if fk > 0.4 * RATE:
			break
		tau = 1.9 / (1.0 + 0.75 * (k - 1))
		out += (1.0 / k**1.35) * np.exp(-t / tau) * np.sin(2.0 * math.pi * fk * t + k * 0.4)

	# Body resonances of the instrument: two fixed modes that do not move with
	# the played note, which is what makes it read as a body instead of a tone.
	for mode_hz, gain, tau in ((112.0, 0.30, 0.20), (178.0, 0.16, 0.13)):
		out += gain * np.exp(-t / tau) * np.sin(2.0 * math.pi * mode_hz * t)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.008 * RATE))
	thump = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0025 * RATE))
	b, a = butter(2, 900.0 / (RATE / 2), btype="low")
	out[:length] += 0.06 * lfilter(b, a, thump)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.004) * _release(n, 0.04)


def woodblock(freq: float, seconds: float, velocity: float, *, seed: int = 0) -> np.ndarray:
	"""A split bamboo or wooden block: two inharmonic modes and a dry click."""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	out = np.zeros(n)
	for ratio, gain, tau in ((1.0, 1.0, 0.055), (2.58, 0.42, 0.021), (4.12, 0.18, 0.011)):
		out += gain * np.exp(-t / tau) * np.sin(2.0 * math.pi * freq * ratio * t)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.004 * RATE))
	click = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0009 * RATE))
	b, a = butter(2, [1400.0 / (RATE / 2), 7500.0 / (RATE / 2)], btype="band")
	out[:length] += 0.35 * lfilter(b, a, click)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0008) * _release(n, 0.006)


def clapper(freq: float, seconds: float, velocity: float, *, seed: int = 0) -> np.ndarray:
	"""Three wooden plates hitting each other, the `pa` of a 竹板."""
	n = max(1, int(seconds * RATE))
	out = np.zeros(n)
	rng = np.random.default_rng(seed)
	for index, offset in enumerate((0.0, 0.011, 0.019)):
		start = int(offset * RATE)
		if start >= n:
			break
		length = min(n - start, int(0.05 * RATE))
		t = np.arange(length) / RATE
		body = 0.7 ** index * np.exp(-t / 0.014) * np.sin(2.0 * math.pi * freq * (1.0 + 0.04 * index) * t)
		burst_length = min(length, int(0.006 * RATE))
		burst = rng.standard_normal(burst_length) * np.exp(-np.arange(burst_length) / (0.0015 * RATE))
		b, a = butter(2, [900.0 / (RATE / 2), 5200.0 / (RATE / 2)], btype="band")
		body[:burst_length] += 0.5 * lfilter(b, a, burst)
		out[start : start + length] += body

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _release(n, 0.004)


def chime(freq: float, seconds: float, velocity: float, *, seed: int = 0) -> np.ndarray:
	"""A bronze bell: inharmonic partials that decay at very different rates."""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	out = np.zeros(n)
	for ratio, gain, tau in (
		(1.0, 1.0, seconds * 0.45),
		(2.41, 0.55, seconds * 0.26),
		(3.86, 0.32, seconds * 0.15),
		(5.43, 0.20, seconds * 0.09),
		(7.91, 0.10, seconds * 0.055),
	):
		if freq * ratio > 0.45 * RATE:
			break
		# A slight beating between two close modes is what makes a struck metal
		# body shimmer instead of ringing like a sine.
		out += gain * np.exp(-t / tau) * (
			np.sin(2.0 * math.pi * freq * ratio * t)
			+ 0.35 * np.sin(2.0 * math.pi * freq * ratio * 1.0021 * t)
		)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.003 * RATE))
	strike = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0007 * RATE))
	b, a = butter(2, [3000.0 / (RATE / 2), 12000.0 / (RATE / 2)], btype="band")
	out[:length] += 0.25 * lfilter(b, a, strike)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0012) * _release(n, 0.05)


def drum(freq: float, seconds: float, velocity: float, *, seed: int = 0) -> np.ndarray:
	"""A tanggu: the head drops in pitch as the skin relaxes after the strike."""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	pitch = 1.0 + 0.85 * np.exp(-t / 0.045)
	phase = 2.0 * math.pi * np.cumsum(freq * pitch) / RATE
	out = np.exp(-t / (seconds * 0.28)) * np.sin(phase)
	out += 0.30 * np.exp(-t / (seconds * 0.12)) * np.sin(0.5 * phase + 0.6)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.03 * RATE))
	skin = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.006 * RATE))
	b, a = butter(2, 2400.0 / (RATE / 2), btype="low")
	out[:length] += 0.45 * lfilter(b, a, skin)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.001) * _release(n, 0.05)


def pad(freqs: list[float], seconds: float, velocity: float, *, seed: int = 0) -> np.ndarray:
	"""A breathy sustained chord, the silk behind the plucked parts.

	It is deliberately dull: a pad that competes with the melody makes a loop
	tiring within a minute, so the upper partials are weak and the attack is
	slow enough that the ear never fixes on it.
	"""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	out = np.zeros(n)
	for index, freq in enumerate(freqs):
		vibrato = 1.0 + 0.0025 * np.sin(2.0 * math.pi * (4.3 + 0.2 * index) * t)
		phase = 2.0 * math.pi * np.cumsum(freq * vibrato) / RATE
		for k in range(1, 7):
			if freq * k > 0.4 * RATE:
				break
			out += (1.0 / k**2.1) * np.sin(k * phase + index * 0.9) * np.exp(-t / (seconds * 2.2))

	rng = np.random.default_rng(seed)
	breath = rng.standard_normal(n) * 0.05
	b, a = butter(2, [420.0 / (RATE / 2), 2600.0 / (RATE / 2)], btype="band")
	breath = lfilter(b, a, breath)
	out += breath * np.minimum(1.0, t / max(seconds * 0.4, 1e-3))

	out /= max(np.max(np.abs(out)), 1e-9)
	envelope = _attack(n, seconds * 0.22) * _release(n, seconds * 0.35)
	return out * velocity * envelope


def synth_lead(
	freq: float,
	seconds: float,
	velocity: float,
	*,
	wave: str = "saw",
	brightness: float = 1.0,
	filter_decay: float = 0.16,
	attack: float = 0.0035,
	release: float = 0.035,
	detune_cents: float = 7.0,
	vibrato_hz: float = 5.4,
	vibrato_depth: float = 0.0028,
	slide_semitones: float = 0.0,
	seed: int = 0,
) -> np.ndarray:
	"""An electronic lead: the hook of the remix.

	Additive rather than sampled: `saw` and `square` are built from their own
	harmonic series and every partial above 0.42 Nyquist is dropped, so the tone
	cannot alias however high the line is written. The filter envelope opens on the
	attack and closes within `filter_decay`, which is what makes a synth line read
	as plucked rather than as a held organ.
	"""
	del seed  # the tone is deterministic without noise
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE

	if wave == "saw":
		weights = {k: 1.0 / k**0.95 for k in range(1, 15)}
	elif wave == "square":
		weights = {k: 1.0 / k**0.92 for k in range(1, 15, 2)}
		weights[2] = 0.28
	elif wave == "bell_pluck":
		weights = dict(zip(range(1, 9), (1.0, 0.72, 0.48, 0.30, 0.18, 0.11, 0.06, 0.035)))
	else:
		raise SystemExit(f"synth_lead: unknown wave {wave!r}")

	# Two detuned copies of the same voice. The beating between them is the width
	# a single oscillator cannot give.
	phases = []
	for sign in (-0.5, 0.5):
		pitch = 2.0 ** (detune_cents * sign / 1200.0)
		scoop = 2.0 ** (slide_semitones * np.exp(-t / 0.018) / 12.0) if slide_semitones else 1.0
		vibrato = 1.0 + vibrato_depth * np.sin(2.0 * math.pi * vibrato_hz * t) * np.clip((t - 0.13) / 0.20, 0.0, 1.0)
		phases.append(2.0 * math.pi * np.cumsum(freq * pitch * scoop * vibrato) / RATE)

	body = max(seconds * 0.65, 0.12) if wave == "bell_pluck" else max(seconds * 2.4, 0.55)
	rolloff_hz = 4500.0 * brightness + 2500.0
	out = np.zeros(n)
	for k in sorted(weights):
		fk = freq * k
		if fk > 0.42 * RATE:
			break
		decay = body / (1.0 + (0.50 if wave == "bell_pluck" else 0.22) * (k - 1))
		envelope = np.exp(-t / decay)
		if k >= 2:
			# Bright at the attack and darker a few tens of milliseconds later, per
			# partial, so the top of the series does not ring on past the gesture.
			envelope = envelope * (0.42 + 0.58 * np.exp(-t / (filter_decay / (1.0 + 0.35 * (k - 1)))))
			envelope = envelope / (1.0 + (fk / rolloff_hz) ** 2.4)
		for phase in phases:
			out += weights[k] * envelope * np.sin(k * phase + k * 0.13)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, attack) * _release(n, release)


def synth_bass(freq: float, seconds: float, velocity: float, *, brightness: float = 1.0, decay: float = 0.20, seed: int = 0) -> np.ndarray:
	"""An electronic bass with a short pitch punch and a saturated body.

	The octave bounce of the remix lives here: the fundamental carries the note, the
	second harmonic gives it the rubber of the octave jump, and everything above is
	filtered away within a fifth of a second so the low end stays clear of the chord
	chops above it.
	"""
	del seed
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	punch = 1.0 + 0.038 * np.exp(-t / 0.010)
	phase = 2.0 * math.pi * np.cumsum(freq * punch) / RATE

	out = np.exp(-t / max(seconds * 1.4, 0.35)) * np.sin(phase)
	out += 0.62 * np.exp(-t / max(seconds * 0.9, 0.22)) * np.sin(2.0 * phase + 0.3)
	for k in range(3, 9):
		if freq * k > 0.42 * RATE:
			break
		out += (0.45 / k**1.15) * brightness * np.exp(-t / (decay / (0.6 + 0.45 * k))) * np.sin(k * phase + k * 0.4)

	out = np.tanh(1.15 * out)
	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0025) * _release(n, 0.022)


def synth_chord_stab(
	freqs: list[float],
	seconds: float,
	velocity: float,
	*,
	brightness: float = 1.0,
	seed: int = 0,
) -> np.ndarray:
	"""A short electric piano chord chop for the off beats.

	Each note decays like a body, not like a gate: the fundamental rings for the
	length of the stab while the upper partials are gone within tens of
	milliseconds. That is what keeps four chops per bar from becoming a wall.
	"""
	del seed
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	weights = (1.0, 0.62, 0.38, 0.22, 0.12, 0.07)
	out = np.zeros(n)
	for freq in freqs:
		for k, weight in enumerate(weights, start=1):
			if freq * k > 0.42 * RATE:
				break
			decay = (0.13 + 0.16 * seconds) / (1.0 + 0.55 * (k - 1))
			out += weight * brightness ** (0.18 * (k - 1)) * np.exp(-t / decay) * np.sin(2.0 * math.pi * freq * k * t + k * 0.6)

	out /= max(np.max(np.abs(out)), 1e-9)
	envelope = np.exp(-t / max(seconds * 0.50, 0.07)) * _attack(n, 0.002) * _release(n, 0.024)
	return out * velocity * envelope


def pumped_pad(
	freqs: list[float],
	seconds: float,
	bpm: float,
	velocity: float,
	*,
	duck_depth: float = 0.65,
	seed: int = 0,
) -> np.ndarray:
	"""A warm sustained chord that ducks under every kick.

	This is the sidechain pump of a dance mix made explicit: the gain follows a
	quarter note cycle of the drum tempo, so the chord breathes with the beat
	without a compressor and without a sample of latency.
	"""
	del seed
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	out = np.zeros(n)
	for index, freq in enumerate(freqs):
		for cents in (-5.0, 5.0):
			phase = 2.0 * math.pi * freq * 2.0 ** (cents / 1200.0) * t
			offset = 0.4 if cents > 0.0 else 0.0
			for k in range(1, 7):
				if freq * k > 0.42 * RATE:
					break
				out += (1.0 / k**1.75) * np.sin(k * phase + index * 0.7 + offset)

	b, a = butter(2, 2300.0 / (RATE / 2), btype="low")
	out = lfilter(b, a, out)

	beat_phase = (t * bpm / 60.0) % 1.0
	pump = 1.0 - duck_depth * np.exp(-beat_phase / 0.18)

	out /= max(np.max(np.abs(out)), 1e-9)
	envelope = pump * _attack(n, 0.03) * _release(n, 0.055)
	return out * velocity * envelope


def synth_kick(
	seconds: float = 0.22,
	velocity: float = 1.0,
	*,
	start_hz: float = 145.0,
	end_hz: float = 50.0,
	pitch_decay: float = 0.024,
	body_decay: float = 0.068,
	click: float = 0.34,
	seed: int = 0,
) -> np.ndarray:
	"""A dance kick: a sweep from 145 Hz to 50 Hz plus a beater click.

	The sweep, not the level, is what makes a kick audible on a laptop speaker: the
	ear follows the drop even when the fundamental is below what the driver can
	reproduce, so the hit reads as punch instead of as a dull thump.
	"""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	pitch = end_hz + (start_hz - end_hz) * np.exp(-t / pitch_decay)
	phase = 2.0 * math.pi * np.cumsum(pitch) / RATE
	out = np.exp(-t / body_decay) * np.sin(phase)
	out += 0.15 * np.exp(-t / (body_decay * 0.45)) * np.sin(2.0 * phase)

	if click > 0.0:
		rng = np.random.default_rng(seed)
		length = max(1, int(0.003 * RATE))
		burst = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0009 * RATE))
		b, a = butter(2, [1800.0 / (RATE / 2), 6500.0 / (RATE / 2)], btype="band")
		burst = lfilter(b, a, burst)
		out[:length] += click * burst / max(float(np.max(np.abs(burst))), 1e-9)

	out = np.tanh(1.25 * out)
	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0005) * _release(n, 0.015)


def synth_snare(
	seconds: float = 0.17,
	velocity: float = 1.0,
	*,
	body_hz: float = 205.0,
	clap_mix: float = 0.90,
	seed: int = 0,
) -> np.ndarray:
	"""A clap and a snare together: three hands over a tuned body.

	A single noise burst on 2 and 4 reads as a hiss; the three taps a few
	milliseconds apart are what make the ear hear a clap, and the body under them
	keeps the hit in the key instead of floating above the mix.
	"""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	body = body_hz * (1.0 + 0.35 * np.exp(-t / 0.012))
	phase = 2.0 * math.pi * np.cumsum(body) / RATE

	rng = np.random.default_rng(seed)
	taps = np.zeros(n)
	for offset, gain in ((0.0, 1.0), (0.008, 0.82), (0.015, 0.62)):
		start = int(offset * RATE)
		if start >= n:
			break
		length = min(n - start, max(1, int(0.03 * RATE)))
		taps[start : start + length] += gain * rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0055 * RATE))
	tail = rng.standard_normal(n) * np.exp(-t / 0.052)
	b, a = butter(2, [1300.0 / (RATE / 2), 9500.0 / (RATE / 2)], btype="band")
	taps = lfilter(b, a, taps + 0.55 * tail)
	taps /= max(float(np.max(np.abs(taps))), 1e-9)

	out = 0.38 * np.exp(-t / 0.036) * np.sin(phase) + clap_mix * taps
	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0008) * _release(n, 0.012)


def synth_hat(seconds: float = 0.055, velocity: float = 1.0, *, open_hat: bool = False, seed: int = 0) -> np.ndarray:
	"""A hi hat: high passed noise with a faint metallic overtone.

	Pure noise reads as tape hiss; three inharmonic sines at the top end give it the
	metal of a cymbal without the cost of a full additive cymbal model.
	"""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	rng = np.random.default_rng(seed)
	b, a = butter(2, 5500.0 / (RATE / 2), btype="high")
	out = lfilter(b, a, rng.standard_normal(n))
	out += 0.12 * (
		np.sin(2.0 * math.pi * 7140.0 * t) + np.sin(2.0 * math.pi * 9420.0 * t) + np.sin(2.0 * math.pi * 11850.0 * t)
	) / 3.0
	out *= np.exp(-t / (0.095 if open_hat else 0.024))
	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0008) * _release(n, 0.008)


def midi_piano(
	freq: float,
	seconds: float,
	velocity: float,
	*,
	brightness: float = 1.0,
	honky: float = 1.6,
	decay: float = 0.65,
	seed: int = 0,
) -> np.ndarray:
	"""An upright piano: two strings per note, slightly out of tune.

	`honky` is the detune of the second string in cents. A real piano has two or
	three strings per note and they never agree exactly, and that slow beating is
	what makes the note read as a piano instead of as a sine with an envelope. The
	upper partials die much faster than the fundamental, which is why the low notes
	of a piano sound warm and its high notes sound thin.
	"""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	weights = (1.0, 0.72, 0.48, 0.34, 0.24, 0.17, 0.12, 0.085, 0.06, 0.04, 0.028, 0.018)
	out = np.zeros(n)
	for sign in (-1.0, 1.0):
		pitch = 2.0 ** (honky * sign / 1200.0)
		for k, weight in enumerate(weights, start=1):
			fk = freq * pitch * k * math.sqrt(1.0 + 1.6e-4 * k * k)
			if fk > 0.42 * RATE:
				break
			tau = decay / (1.0 + 0.45 * (k - 1) ** 1.15)
			out += 0.5 * weight * brightness ** (0.18 * (k - 1)) * np.exp(-t / tau) * np.sin(2.0 * math.pi * fk * t + k * 0.4)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.0035 * RATE))
	hammer = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0010 * RATE))
	b, a = butter(2, [1600.0 / (RATE / 2), 7000.0 / (RATE / 2)], btype="band")
	hammer = lfilter(b, a, hammer)
	out[:length] += 0.10 * hammer / max(float(np.max(np.abs(hammer))), 1e-9)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0012) * _release(n, 0.025)


def midi_pizzicato(freq: float, seconds: float, velocity: float, *, decay: float = 0.16, brightness: float = 1.0, seed: int = 0) -> np.ndarray:
	"""A plucked string section: short, woody and a little blunt.

	The GM pizzicato patch is one gesture and no sustain, so everything here is
	tuned for the attack: the pitch settles within eleven milliseconds and the
	whole note is gone in a fifth of a second.
	"""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	settle = 1.0 + 0.009 * np.exp(-t / 0.011)
	phase = 2.0 * math.pi * np.cumsum(freq * settle) / RATE
	weights = (1.0, 0.65, 0.36, 0.20, 0.11, 0.06, 0.03, 0.015)
	out = np.zeros(n)
	for k, weight in enumerate(weights, start=1):
		if freq * k > 0.42 * RATE:
			break
		tau = decay / (1.0 + 0.65 * (k - 1))
		out += weight * brightness ** (0.14 * (k - 1)) * np.exp(-t / tau) * np.sin(k * phase + k * 0.5)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.004 * RATE))
	pluck = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0012 * RATE))
	b, a = butter(2, [650.0 / (RATE / 2), 2600.0 / (RATE / 2)], btype="band")
	pluck = lfilter(b, a, pluck)
	out[:length] += 0.08 * pluck / max(float(np.max(np.abs(pluck))), 1e-9)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0018) * _release(n, 0.018)


def midi_marimba(freq: float, seconds: float, velocity: float, *, decay: float = 0.24, seed: int = 0) -> np.ndarray:
	"""A rosewood bar: a tuned fundamental with two very short bar modes above it."""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	out = np.zeros(n)
	for ratio, gain, tau in ((1.0, 1.0, decay), (3.98, 0.34, decay * 0.28), (9.2, 0.09, 0.018)):
		if freq * ratio > 0.42 * RATE:
			break
		out += gain * np.exp(-t / tau) * np.sin(2.0 * math.pi * freq * ratio * t)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.0025 * RATE))
	tap = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0007 * RATE))
	b, a = butter(2, [1800.0 / (RATE / 2), 5200.0 / (RATE / 2)], btype="band")
	tap = lfilter(b, a, tap)
	out[:length] += 0.09 * tap / max(float(np.max(np.abs(tap))), 1e-9)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0008) * _release(n, 0.018)


def midi_brass(freq: float, seconds: float, velocity: float, *, brightness: float = 1.0, seed: int = 0) -> np.ndarray:
	"""A small brass section: the lip bloom is the whole character.

	A brass note does not start with its full spectrum. The higher partials arrive
	a few milliseconds after the fundamental as the lips settle into the standing
	wave, and that is the `bloom` term below. Without it the patch sounds like an
	organ with the vibrato turned up.
	"""
	del seed
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	weights = (0.85, 1.0, 0.78, 0.56, 0.38, 0.24, 0.15, 0.09, 0.05, 0.03)
	out = np.zeros(n)
	for cents in (-3.5, 3.5):
		vibrato = 1.0 + 0.0022 * np.sin(2.0 * math.pi * 5.2 * t) * np.clip((t - 0.16) / 0.18, 0.0, 1.0)
		phase = 2.0 * math.pi * np.cumsum(freq * 2.0 ** (cents / 1200.0) * vibrato) / RATE
		for k, weight in enumerate(weights, start=1):
			if freq * k > 0.42 * RATE:
				break
			envelope = np.exp(-t / max(seconds * 1.6, 0.30))
			if k >= 2:
				bloom = (1.0 - np.exp(-t / (0.010 + 0.003 * k))) * (0.55 + 0.45 * np.exp(-t / 0.14))
				envelope = envelope * bloom
			out += 0.5 * weight * brightness ** (0.16 * (k - 1)) * envelope * np.sin(k * phase + k * 0.3)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.006) * _release(n, 0.028)


def midi_accordion(freq: float, seconds: float, velocity: float, *, detune_cents: float = 6.5, seed: int = 0) -> np.ndarray:
	"""A musette accordion: two reeds tuned apart on purpose.

	The tremolo of a musette is not vibrato, it is two reeds at a fixed interval
	beating against each other, so the detune has to be large enough to hear as a
	chorus and small enough to stay one note.
	"""
	del seed
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	weights = (1.0, 0.58, 0.66, 0.32, 0.40, 0.18, 0.20, 0.09, 0.08)
	out = np.zeros(n)
	for sign in (-1.0, 1.0):
		phase = 2.0 * math.pi * freq * 2.0 ** (detune_cents * sign / 1200.0) * t
		for k, weight in enumerate(weights, start=1):
			if freq * k > 0.42 * RATE:
				break
			out += 0.5 * weight * np.exp(-t / max(seconds * 1.8, 0.30)) * np.sin(k * phase + k * 0.2)

	b, a = butter(2, 4200.0 / (RATE / 2), btype="low")
	out = lfilter(b, a, out)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.012) * _release(n, 0.030)


def midi_bass(freq: float, seconds: float, velocity: float, *, decay: float = 0.28, seed: int = 0) -> np.ndarray:
	"""An upright bass played with a finger: round, short and a little woody."""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	weights = (1.0, 0.78, 0.42, 0.22, 0.11, 0.05, 0.025)
	out = np.zeros(n)
	for k, weight in enumerate(weights, start=1):
		if freq * k > 0.42 * RATE:
			break
		out += weight * np.exp(-t / (decay / (1.0 + 0.55 * (k - 1)))) * np.sin(2.0 * math.pi * freq * k * t + k * 0.3)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.006 * RATE))
	thump = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0018 * RATE))
	b, a = butter(2, [280.0 / (RATE / 2), 1400.0 / (RATE / 2)], btype="band")
	thump = lfilter(b, a, thump)
	out[:length] += 0.08 * thump / max(float(np.max(np.abs(thump))), 1e-9)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.003) * _release(n, 0.022)


def midi_drum_kick(seconds: float = 0.16, velocity: float = 1.0, *, seed: int = 0) -> np.ndarray:
	"""A dry acoustic kick, much lighter than the dance kick of the remix."""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	pitch = 54.0 + 51.0 * np.exp(-t / 0.018)
	phase = 2.0 * math.pi * np.cumsum(pitch) / RATE
	out = np.exp(-t / 0.048) * np.sin(phase)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.004 * RATE))
	beater = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0012 * RATE))
	b, a = butter(2, [800.0 / (RATE / 2), 3200.0 / (RATE / 2)], btype="band")
	beater = lfilter(b, a, beater)
	out[:length] += 0.22 * beater / max(float(np.max(np.abs(beater))), 1e-9)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0006) * _release(n, 0.012)


def midi_drum_snare(seconds: float = 0.14, velocity: float = 1.0, *, brush: bool = False, seed: int = 0) -> np.ndarray:
	"""A light acoustic snare, or a brush sweep on the same skin."""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	shell = 205.0 * (1.0 + 0.22 * np.exp(-t / 0.010))
	phase = 2.0 * math.pi * np.cumsum(shell) / RATE
	body = 0.35 * np.exp(-t / 0.028) * np.sin(phase)

	rng = np.random.default_rng(seed)
	wires = rng.standard_normal(n) * np.exp(-t / (0.065 if brush else 0.042))
	b, a = butter(2, [1800.0 / (RATE / 2), 9000.0 / (RATE / 2)], btype="band")
	wires = lfilter(b, a, wires)
	wires /= max(float(np.max(np.abs(wires))), 1e-9)

	out = body + 0.90 * wires
	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0008) * _release(n, 0.012)


def midi_rim(seconds: float = 0.06, velocity: float = 1.0, *, seed: int = 0) -> np.ndarray:
	"""A sidestick: the stick laid across the rim, so almost no drum body."""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	out = np.exp(-t / 0.014) * np.sin(2.0 * math.pi * 880.0 * t)
	out += 0.48 * np.exp(-t / 0.008) * np.sin(2.0 * math.pi * 2240.0 * t)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.002 * RATE))
	click = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0006 * RATE))
	b, a = butter(2, [1500.0 / (RATE / 2), 6500.0 / (RATE / 2)], btype="band")
	click = lfilter(b, a, click)
	out[:length] += 0.35 * click / max(float(np.max(np.abs(click))), 1e-9)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0005) * _release(n, 0.006)


def midi_shaker(seconds: float = 0.045, velocity: float = 1.0, *, seed: int = 0) -> np.ndarray:
	"""A shaker: noise with a soft swell instead of a hard attack.

	The envelope is the point. A shaker has no transient at all, the beads inside
	take a few milliseconds to reach the shell, and that rounded `t * exp(-t)` shape
	is what keeps a sixteenth note pattern from sounding like a hi hat.
	"""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	rng = np.random.default_rng(seed)
	b, a = butter(2, [4800.0 / (RATE / 2), 13000.0 / (RATE / 2)], btype="band")
	out = lfilter(b, a, rng.standard_normal(n))
	swell = (t / 0.008) * np.exp(1.0 - t / 0.008)
	out *= swell * np.exp(-t / 0.014)
	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _release(n, 0.006)


def midi_triangle(seconds: float = 0.35, velocity: float = 1.0, *, seed: int = 0) -> np.ndarray:
	"""A triangle: inharmonic metal, struck once, left to ring."""
	n = max(1, int(seconds * RATE))
	t = np.arange(n) / RATE
	out = np.zeros(n)
	for freq, gain, tau in ((3120.0, 1.0, 0.18), (5890.0, 0.58, 0.14), (8740.0, 0.34, 0.10), (11420.0, 0.18, 0.07)):
		if freq > 0.42 * RATE:
			break
		out += gain * np.exp(-t / tau) * np.sin(2.0 * math.pi * freq * t)

	rng = np.random.default_rng(seed)
	length = max(1, int(0.0015 * RATE))
	strike = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0005 * RATE))
	b, a = butter(2, [4000.0 / (RATE / 2), 12000.0 / (RATE / 2)], btype="band")
	strike = lfilter(b, a, strike)
	out[:length] += 0.15 * strike / max(float(np.max(np.abs(strike))), 1e-9)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _attack(n, 0.0006) * _release(n, 0.03)


def card_snap(seconds: float, velocity: float, *, seed: int = 0) -> np.ndarray:
	"""A card landing on felt: a sharp high transient over a very soft thud."""
	n = max(1, int(seconds * RATE))
	out = np.zeros(n)
	rng = np.random.default_rng(seed)
	length = max(1, int(0.012 * RATE))
	burst = rng.standard_normal(length) * np.exp(-np.arange(length) / (0.0022 * RATE))
	b, a = butter(2, [2200.0 / (RATE / 2), 14000.0 / (RATE / 2)], btype="band")
	out[:length] += lfilter(b, a, burst)
	if length < n:
		t = np.arange(n - length) / RATE
		out[length:] += 0.30 * np.exp(-t / 0.020) * np.sin(2.0 * math.pi * 170.0 * t)

	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity * _release(n, 0.004)


def card_rustle(seconds: float, velocity: float, *, seed: int = 0) -> np.ndarray:
	"""Many cards sliding over each other: granular noise, not one burst."""
	n = max(1, int(seconds * RATE))
	rng = np.random.default_rng(seed)
	out = np.zeros(n)
	grain = max(1, int(0.012 * RATE))
	position = 0
	while position < n:
		length = min(grain, n - position)
		envelope = np.exp(-np.arange(length) / (0.004 * RATE)) * (0.4 + 0.6 * rng.random())
		out[position : position + length] += envelope * rng.standard_normal(length)
		position += int(grain * rng.uniform(0.45, 1.15))

	b, a = butter(2, [1500.0 / (RATE / 2), 8000.0 / (RATE / 2)], btype="band")
	out = lfilter(b, a, out)
	# Fade the whole gesture in and out so it reads as one motion of a hand.
	fade = min(n, int(0.06 * RATE))
	out[:fade] *= np.linspace(0.0, 1.0, fade)
	out[-fade:] *= np.linspace(1.0, 0.0, fade)
	out /= max(np.max(np.abs(out)), 1e-9)
	return out * velocity


def room_reverb(dry: np.ndarray, *, seed: int, seconds: float = 1.15, wet: float = 0.28, decay: float = 0.42) -> np.ndarray:
	"""A small wooden room: a short diffuse tail plus a few early reflections.

	Two decorrelated impulse responses are used so the stereo image opens up
	without any explicit panning of the instruments.
	"""
	channels = []
	for channel in range(2):
		length = int(seconds * RATE)
		rng = np.random.default_rng(seed + channel * 7919)
		impulse = rng.standard_normal(length) * np.exp(-np.arange(length) / (decay * RATE))
		b, a = butter(2, 5200.0 / (RATE / 2), btype="low")
		impulse = lfilter(b, a, impulse)
		for delay, gain in ((0.011, 0.55), (0.017, 0.42), (0.026, 0.34), (0.039, 0.26), (0.054, 0.19)):
			index = int(delay * RATE) + channel * 37
			if index < length:
				impulse[index] += gain
		impulse[: int(0.010 * RATE)] = 0.0
		impulse /= max(np.max(np.abs(impulse)), 1e-9)
		channels.append(impulse)

	# `dry` is stereo: each side is convolved with its own decorrelated impulse
	# response, which is what widens the image without panning any instrument.
	if dry.ndim == 1:
		dry = np.stack([dry, dry], axis=1)
	tail = np.stack(
		[fftconvolve(dry[:, channel], impulse)[: dry.shape[0]] for channel, impulse in enumerate(channels)],
		axis=1,
	)
	return tail * wet


def pan(mono: np.ndarray, position: float) -> np.ndarray:
	"""Equal power panning, -1 hard left, 0 centre, +1 hard right."""
	position = max(-1.0, min(1.0, position))
	angle = (position + 1.0) * math.pi / 4.0
	return np.stack([mono * math.cos(angle), mono * math.sin(angle)], axis=1)


def wrap_add(buffer: np.ndarray, position: int, signal: np.ndarray, gain: float) -> None:
	"""Add `signal` at `position`, wrapping past the loop end back to the start."""
	length = buffer.shape[0]
	position %= length
	room = min(signal.shape[0], length - position)
	buffer[position : position + room] += signal[:room] * gain
	rest = signal.shape[0] - room
	if rest > 0:
		buffer[:rest] += signal[room:] * gain


# ---------------------------------------------------------------------------
# Score
# ---------------------------------------------------------------------------

# D major pentatonic with the two extra notes the harmony needs.
SCALE = {"D": 2, "E": 4, "F#": 6, "G": 7, "A": 9, "B": 11, "C#": 1}


def parse_phrase(text: str, *, expected_beats: float | None = None) -> list[tuple[float, int, float]]:
	"""`"A4/1 D5/0.5 . F#4/2"` to (offset in beats, midi note, length in beats).

	A `.` token is a rest that advances the cursor without a note. A bare `.` counts
	one beat, which is exactly the trap that makes an eight token bar nine beats
	long, so `expected_beats` turns a miscounted bar into an error here instead of
	into a melody that drifts against the harmony.
	"""
	events: list[tuple[float, int, float]] = []
	cursor = 0.0
	for token in text.split():
		name, _, length_text = token.partition("/")
		length = float(length_text) if length_text else 1.0
		if name != ".":
			events.append((cursor, note_number(name), length))
		cursor += length
	if expected_beats is not None and abs(cursor - expected_beats) > 1e-6:
		raise ValueError(f"phrase is {cursor} beats, expected {expected_beats}: {text!r}")
	return events


def phrase_end(events: list[tuple[float, int, float]]) -> float:
	"""The beat at which the last note of a one bar phrase stops sounding."""
	return max((offset + length for offset, _, length in events), default=0.0)


def chord_notes(root: str, quality: str, octave: int) -> list[int]:
	"""Chord tones as MIDI numbers. Only the qualities this score uses."""
	root_pc = _NOTE_OFFSETS[root]
	intervals = {
		"maj": (0, 4, 7),
		"min": (0, 3, 7),
		"maj7": (0, 4, 7, 11),
		"min7": (0, 3, 7, 10),
		"add9": (0, 4, 7, 14),
		"6": (0, 4, 7, 9),
		"sus4": (0, 5, 7),
		"9sus4": (0, 5, 7, 10, 14),
	"7": (0, 4, 7, 10),
	}[quality]
	return [12 * (octave + 1) + ((root_pc + interval) % 12) + 12 * ((root_pc + interval) // 12) for interval in intervals]


class Track:
	"""One stereo buffer with a fixed length, plus the helpers to fill it."""

	def __init__(self, seconds: float, loop_seconds: float, seed: int) -> None:
		self.seconds = seconds
		self.beats_per_second = 1.0
		self.loop_samples = int(round(loop_seconds * RATE))
		# The buffer is longer than the loop by the reverb tail, so a note that
		# starts near the end can ring past the seam; the tail is folded back
		# afterwards.
		self.tail_samples = int(1.4 * RATE)
		self.dry = np.zeros((self.loop_samples + self.tail_samples, 2))
		self.rng = np.random.default_rng(seed)
		self.seed = seed
		self._instances = 0

	def _seed(self) -> int:
		self._instances += 1
		return self.seed * 100003 + self._instances

	def add(
		self,
		mono: np.ndarray,
		beat: float,
		beats_per_second: float,
		position: float,
		gain: float,
		*,
		humanize: bool = True,
		) -> None:
		"""Add one mono event.

		`humanize=False` keeps a drum or a bass dead centre and unjittered, which a
		groove needs and a plucked phrase does not.
		"""
		samples = int(round((beat / beats_per_second) * RATE))
		if humanize:
			gain *= 0.94 + 0.12 * self.rng.random()  # a human does not hit twice the same
			position = max(-0.85, min(0.85, position + self.rng.uniform(-0.06, 0.06)))
		wrap_add(self.dry, samples, pan(mono, position), gain)

	def pluck(self, note: int, beat: float, length: float, seconds: float, velocity: float, position: float, **kwargs) -> None:
		del length  # the note length is already carried by the decay and the render time
		signal = pluck(midi_hz(note), seconds, velocity, seed=self._seed(), **kwargs)
		self.add(signal, beat, self.beats_per_second, position, 1.0)

	def finish(self, *, peak_dbfs: float, rms_dbfs: float, wet: float, reverb_decay: float) -> np.ndarray:
		reverberated = room_reverb(self.dry, seed=self.seed, wet=wet, decay=reverb_decay)
		mixed = self.dry + reverberated
		loop = mixed[: self.loop_samples].copy()
		loop[: self.tail_samples] += mixed[self.loop_samples :]
		loop = self._fade_seam(loop)
		return normalise(self._tame_peaks(loop), peak_dbfs=peak_dbfs, rms_dbfs=rms_dbfs)

	@staticmethod
	def _tame_peaks(loop: np.ndarray) -> np.ndarray:
		"""Round off isolated transient spikes so the loudness target is reachable.

		A drum hit is a handful of samples far above the sustained level, and a
		peak normaliser has to back the whole track off to leave room for it, which
		is what makes a percussive loop quiet. A soft knee above 2.6x the RMS rounds
		those samples towards the body without touching anything that carries the
		tone, so the mix keeps its punch and still gains level.
		"""
		rms = float(np.sqrt(np.mean(loop**2)))
		if rms <= 1e-9:
			return loop
		threshold = 2.6 * rms
		knee = 0.65 * rms
		magnitude = np.abs(loop)
		excess = np.maximum(magnitude - threshold, 0.0)
		return np.sign(loop) * np.where(magnitude > threshold, threshold + knee * np.tanh(excess / knee), magnitude)

	def _fade_seam(self, loop: np.ndarray) -> np.ndarray:
		"""Guarantee sample continuity across the loop point.

		The wrap above already makes the energy continuous. What it cannot fix is a
		residual step of a few LSB at the seam, which is audible on headphones as a
		periodic tick. A cross fade is the wrong tool here: mixing in the material
		after the loop point drags the first transient of the next pass into the last
		milliseconds of this one and creates the very step it was meant to remove.
		Distributing the difference over the last few milliseconds keeps the slope
		change below one sample step, so the seam is inaudible without moving any
		energy across it.
		"""
		fade = int(0.004 * RATE)
		if fade * 2 >= loop.shape[0]:
			return loop
		delta = loop[0] - loop[-1]
		ramp = np.linspace(0.0, 1.0, fade)[:, None]
		loop[-fade:] += ramp * delta
		return loop


def normalise(buffer: np.ndarray, *, peak_dbfs: float, rms_dbfs: float) -> np.ndarray:
	"""Scale to a target loudness, then back off if that would clip."""
	peak = float(np.max(np.abs(buffer)))
	if peak <= 1e-9:
		raise SystemExit("a rendered track is silent")
	rms = float(np.sqrt(np.mean(buffer**2)))
	buffer = buffer * (10.0 ** (rms_dbfs / 20.0) / rms)
	peak = float(np.max(np.abs(buffer)))
	ceiling = 10.0 ** (peak_dbfs / 20.0)
	if peak > ceiling:
		buffer = buffer * (ceiling / peak)
	return buffer


# ---------------------------------------------------------------------------
# The three background tracks
# ---------------------------------------------------------------------------


def render_bgm_calm() -> np.ndarray:
	"""116 BPM, 16 bars, 33.1 s. The skin room and the card code room.

	The lightest of the three remixes: a bell lead over off beat chord chops, a
	bouncy bass and a soft kick, with the pad and the clap entering only in the
	second half so ten minutes in the room does not sound like one bar repeated.
	"""
	bpm, bars = 116.0, 16
	bar_seconds = 4.0 * 60.0 / bpm
	seconds = bars * bar_seconds
	track = Track(seconds, seconds, seed=1101)
	track.beats_per_second = bpm / 60.0
	beat_of = track.beats_per_second

	progression = [
		("D", "maj"), ("A", "maj"), ("B", "min"), ("G", "maj"),
		("D", "maj"), ("A", "maj"), ("G", "maj"), ("A", "maj"),
		("G", "maj"), ("A", "maj"), ("F#", "min"), ("B", "min"),
		("E", "min"), ("A", "maj"), ("D", "maj"), ("A", "7"),
	]
	phrases = [
		parse_phrase(text, expected_beats=4.0)
		for text in (
			"F#5/0.5 A5/0.5 F#5/0.5 D5/0.5 E5/0.5 F#5/0.5 D5/1",
			"E5/0.5 A5/0.5 E5/0.5 C#5/0.5 D5/0.5 E5/0.5 A4/1",
			"D5/0.5 F#5/0.5 D5/0.5 B4/0.5 D5/0.5 E5/0.5 F#5/1",
			"G5/0.5 F#5/0.5 E5/0.5 D5/0.5 B4/1 ./1",
			"F#5/0.5 A5/0.5 B5/0.5 A5/0.5 F#5/0.5 E5/0.5 D5/1",
			"E5/0.5 F#5/0.5 A5/0.5 E5/0.5 F#5/0.5 E5/0.5 C#5/1",
			"D5/0.5 E5/0.5 G5/0.5 F#5/0.5 E5/0.5 D5/0.5 B4/1",
			"A4/0.5 B4/0.5 C#5/0.5 E5/0.5 A5/1 ./1",
			"B5/0.5 A5/0.5 G5/0.5 F#5/0.5 G5/0.5 A5/0.5 B5/1",
			"A5/0.5 F#5/0.5 E5/0.5 C#5/0.5 E5/0.5 F#5/0.5 A5/1",
			"F#5/0.5 E5/0.5 C#5/0.5 A4/0.5 C#5/0.5 E5/0.5 F#5/1",
			"D5/0.5 E5/0.5 F#5/0.5 A5/0.5 F#5/1 ./1",
			"G5/0.5 F#5/0.5 E5/0.5 B4/0.5 E5/0.5 F#5/0.5 G5/1",
			"A5/0.5 G5/0.5 F#5/0.5 E5/0.5 C#5/0.5 E5/0.5 A5/1",
			"F#5/0.5 A5/0.5 F#5/0.5 D5/0.5 E5/0.5 F#5/0.5 D5/1",
			"E5/0.5 F#5/0.5 E5/0.5 D5/0.5 C#5/0.5 E5/0.5 ./1",
		)
	]

	for bar in range(bars):
		root, quality = progression[bar]
		tones = chord_notes(root, quality, 3)
		beat = bar * 4.0
		lift = bar >= 8

		# Melody: a bell lead throughout, doubled by the pipa once the loop lifts.
		for offset, note, length in phrases[bar]:
			note_seconds = min(length * 60.0 / bpm * 0.90, 0.55)
			track.add(
				synth_lead(
					midi_hz(note),
					note_seconds,
					0.38,
					wave="bell_pluck",
					brightness=1.05,
					filter_decay=0.13,
					seed=track._seed(),
				),
				beat + offset,
				beat_of,
				0.06,
				1.0,
			)
			if lift:
				track.add(
					pluck(
						midi_hz(note),
						note_seconds + 0.10,
						0.26,
						partials=12,
						decay=0.55,
						brightness=1.14,
						pick=0.17,
						seed=track._seed(),
					),
					beat + offset,
					beat_of,
					-0.24,
					1.0,
				)

		# Chord chop on the off beats, kept below the bell so the parts do not fight
		# for the same band.
		for step, offset in enumerate((0.5, 1.5, 2.5, 3.5)):
			track.add(
				synth_chord_stab([midi_hz(n) for n in tones], 0.16, 0.20, brightness=1.15, seed=track._seed()),
				beat + offset,
				beat_of,
				0.42 if step % 2 == 0 else -0.42,
				1.0,
			)

		if lift:
			track.add(
				pumped_pad(
					[midi_hz(n) for n in tones],
					bar_seconds + 0.04,
					bpm,
					0.14,
					duck_depth=0.55,
					seed=track._seed(),
				),
				beat,
				beat_of,
				0.0,
				1.0,
			)

		# Bass: root, octave, fifth, octave, played as a bounce rather than a line.
		for offset, interval, velocity in ((0.0, -12, 0.16), (1.5, 0, 0.12), (2.0, -5, 0.14), (3.5, 0, 0.12)):
			track.add(
				synth_bass(midi_hz(tones[0] + interval), 0.30, velocity, seed=track._seed()),
				beat + offset,
				beat_of,
				0.0,
				1.0,
				humanize=False,
			)

		# Drums: soft kick, wooden back beat, hats on the off eighths.
		for offset, velocity in ((0.0, 0.18), (2.0, 0.15)):
			track.add(synth_kick(0.20, velocity, seed=track._seed()), beat + offset, beat_of, 0.0, 1.0, humanize=False)
		if bar % 2 == 1:
			track.add(synth_kick(0.15, 0.11, seed=track._seed()), beat + 3.5, beat_of, 0.0, 1.0, humanize=False)
		for offset, frequency, position, velocity in ((1.0, 1240.0, 0.42, 0.18), (3.0, 1120.0, -0.42, 0.15)):
			track.add(woodblock(frequency, 0.12, velocity, seed=track._seed()), beat + offset, beat_of, position, 1.0)
		for step, offset in enumerate((0.5, 1.5, 2.5, 3.5)):
			if bar in (7, 15) and abs(offset - 3.5) < 1e-6:
				track.add(synth_hat(0.17, 0.27, open_hat=True, seed=track._seed()), beat + offset, beat_of, -0.10, 1.0)
				continue
			track.add(
				synth_hat(0.05, 0.25 if step % 2 == 0 else 0.18, seed=track._seed()),
				beat + offset,
				beat_of,
				-0.30 if step % 2 == 0 else 0.30,
				1.0,
			)
		if lift:
			for offset in (1.0, 3.0):
				track.add(synth_snare(0.15, 0.26, seed=track._seed()), beat + offset, beat_of, 0.0, 1.0)
		if bar % 4 == 3:
			track.add(clapper(880.0, 0.12, 0.16, seed=track._seed()), beat + 3.0, beat_of, 0.0, 1.0)

	return track.finish(peak_dbfs=-12.5, rms_dbfs=-25.0, wet=0.14, reverb_decay=0.26)


def render_bgm_lobby() -> np.ndarray:
	"""126 BPM, 16 bars, 30.5 s. The lobby.

	A teahouse band that turns into a remix: the pipa states the tune for four bars,
	the square lead takes it for four, and the saw drop doubles it over four on the
	floor for the second half.
	"""
	bpm, bars = 126.0, 16
	bar_seconds = 4.0 * 60.0 / bpm
	seconds = bars * bar_seconds
	track = Track(seconds, seconds, seed=2203)
	track.beats_per_second = bpm / 60.0
	beat_of = track.beats_per_second

	progression = [
		("D", "maj"), ("G", "maj"), ("A", "maj"), ("D", "maj"),
		("D", "maj"), ("B", "min"), ("E", "min"), ("A", "maj"),
		("G", "maj"), ("A", "maj"), ("F#", "min"), ("B", "min"),
		("G", "maj"), ("A", "maj"), ("D", "maj"), ("A", "7"),
	]
	phrases = [
		parse_phrase(text, expected_beats=4.0)
		for text in (
			"D5/0.5 F#5/0.25 A5/0.25 F#5/0.5 D5/0.5 A4/0.5 D5/0.5 F#5/0.5 ./0.5",
			"G5/0.5 B5/0.25 A5/0.25 G5/0.5 D5/0.5 B4/0.5 D5/0.5 G5/0.5 ./0.5",
			"A5/0.5 F#5/0.25 E5/0.25 C#5/0.5 E5/0.5 A5/0.5 G5/0.5 E5/0.5 ./0.5",
			"F#5/0.5 E5/0.5 D5/0.5 A4/0.5 D5/0.75 F#5/0.25 D5/1",
			"A5/0.5 F#5/0.5 D5/0.25 E5/0.25 F#5/0.5 A5/0.5 B5/0.5 A5/0.5 F#5/0.5",
			"F#5/0.5 D5/0.5 B4/0.25 D5/0.25 F#5/0.5 D5/0.5 E5/0.5 F#5/0.5 D5/0.5",
			"E5/0.5 G5/0.5 B5/0.5 A5/0.5 G5/0.5 F#5/0.5 E5/0.5 D5/0.5",
			"E5/0.5 A5/0.5 E5/0.5 C#5/0.5 E5/0.5 A5/0.5 ./1",
			"B5/0.5 B5/0.25 A5/0.25 G5/0.5 D5/0.5 G5/0.5 A5/0.5 B5/0.5 ./0.5",
			"A5/0.5 A5/0.25 G5/0.25 E5/0.5 C#5/0.5 E5/0.5 F#5/0.5 A5/0.5 ./0.5",
			"A5/0.5 F#5/0.5 C#5/0.5 F#5/0.5 A5/0.5 F#5/0.5 E5/0.5 C#5/0.5",
			"D5/0.5 F#5/0.5 B5/0.5 A5/0.5 F#5/0.5 D5/0.5 B4/0.5 ./0.5",
			"G5/0.5 A5/0.5 B5/0.5 G5/0.5 D5/0.5 G5/0.5 B5/0.5 A5/0.5",
			"A5/0.5 B5/0.25 A5/0.25 E5/0.5 F#5/0.5 A5/0.5 G5/0.5 E5/0.5 C#5/0.5",
			"D5/0.5 F#5/0.5 A5/0.5 F#5/0.5 D5/0.5 E5/0.5 F#5/0.5 D5/0.5",
			"E5/0.5 F#5/0.5 A5/0.5 G5/0.5 E5/0.5 C#5/0.5 ./1",
		)
	]

	for bar in range(bars):
		root, quality = progression[bar]
		tones = chord_notes(root, quality, 3)
		beat = bar * 4.0

		# The tune changes hands every four bars, which is what makes the loop read
		# as a remix rather than as one instrument with the volume up.
		section = 0 if bar < 4 else (1 if bar < 8 else 2)
		for offset, note, length in phrases[bar]:
			note_seconds = min(length * 60.0 / bpm * 0.88, 0.40)
			if section == 0:
				track.add(
					pluck(
						midi_hz(note),
						note_seconds + 0.12,
						0.42,
						partials=13,
						decay=0.45,
						brightness=1.12,
						pick=0.14,
						seed=track._seed(),
					),
					beat + offset,
					beat_of,
					0.02,
					1.0,
				)
				continue
			wave = "square" if section == 1 else "saw"
			# A small scoop on the first note of every fourth bar: the gesture a lead
			# player makes on a downbeat, not a slide on every note.
			scoop = -1.5 if (section == 1 and bar % 4 == 0 and abs(offset) < 1e-6) else 0.0
			track.add(
				synth_lead(
					midi_hz(note),
					note_seconds,
					0.40 if section == 1 else 0.42,
					wave=wave,
					brightness=1.12 if section == 1 else 1.20,
					filter_decay=0.14 if section == 1 else 0.17,
					slide_semitones=scoop,
					seed=track._seed(),
				),
				beat + offset,
				beat_of,
				0.06,
				1.0,
			)
			if section == 2 and (abs(offset) < 1e-6 or abs(offset - 2.0) < 1e-6):
				track.add(
					pluck(
						midi_hz(note),
						note_seconds + 0.10,
						0.26,
						partials=12,
						decay=0.40,
						brightness=1.20,
						pick=0.15,
						seed=track._seed(),
					),
					beat + offset,
					beat_of,
					-0.26,
					1.0,
				)

		# Off beat chop, plus a light string accent so the chop has a folk edge.
		for step, offset in enumerate((0.5, 1.5, 2.5, 3.5)):
			position = 0.45 if step % 2 == 0 else -0.45
			track.add(
				synth_chord_stab([midi_hz(n) for n in tones], 0.15, 0.22, brightness=1.18, seed=track._seed()),
				beat + offset,
				beat_of,
				position,
				1.0,
			)
			if step % 2 == 0:
				track.add(
					pluck(
						midi_hz(tones[2] + 12),
						0.14,
						0.18,
						partials=9,
						decay=0.24,
						brightness=1.18,
						pick=0.13,
						seed=track._seed(),
					),
					beat + offset,
					beat_of,
					-position,
					1.0,
				)

		if section == 2:
			track.add(
				pumped_pad(
					[midi_hz(n) for n in tones],
					bar_seconds + 0.04,
					bpm,
					0.16,
					duck_depth=0.62,
					seed=track._seed(),
				),
				beat,
				beat_of,
				0.0,
				1.0,
			)

		# Bass: an eighth note octave bounce, which is the engine of the groove.
		for offset, interval in ((0.0, -12), (0.5, 0), (1.0, -12), (1.5, 0), (2.0, -5), (2.5, 0), (3.0, -12), (3.5, -5)):
			track.add(
				synth_bass(midi_hz(tones[0] + interval), 0.21, 0.17 if offset % 1.0 == 0.0 else 0.14, seed=track._seed()),
				beat + offset,
				beat_of,
				0.0,
				1.0,
				humanize=False,
			)

		# Drums: four on the floor, clap on 2 and 4, eighth note hats.
		for offset, velocity in ((0.0, 0.21), (1.0, 0.16), (2.0, 0.19), (3.0, 0.16)):
			track.add(synth_kick(0.22, velocity, seed=track._seed()), beat + offset, beat_of, 0.0, 1.0, humanize=False)
		for offset in (1.0, 3.0):
			track.add(synth_snare(0.16, 0.34, seed=track._seed()), beat + offset, beat_of, 0.0, 1.0)
		for step in range(8):
			offset = step * 0.5
			if bar % 2 == 0 and abs(offset - 3.5) < 1e-6:
				track.add(synth_hat(0.17, 0.28, open_hat=True, seed=track._seed()), beat + offset, beat_of, -0.20, 1.0)
				continue
			track.add(
				synth_hat(0.05, 0.27 if step % 2 else 0.19, seed=track._seed()),
				beat + offset,
				beat_of,
				-0.28 if step % 4 < 2 else 0.28,
				1.0,
			)
		for offset in (0.75, 1.75, 2.75, 3.75):
			track.add(woodblock(1680.0, 0.06, 0.09, seed=track._seed()), beat + offset, beat_of, -0.55, 1.0)

		if bar % 4 == 3:
			# A fill only where the phrase leaves the last beat open, so the run never
			# covers a sustained top note.
			start = max(3.0, phrase_end(phrases[bar]))
			for index, note in enumerate((74, 76, 78, 81, 83, 86)):
				position = start + index * 0.25
				if position >= 4.0 - 1e-6:
					break
				track.add(
					pluck(
						midi_hz(note),
						0.12,
						0.16 + 0.02 * index,
						partials=8,
						decay=0.22,
						brightness=1.25,
						pick=0.12,
						seed=track._seed(),
					),
					beat + position,
					beat_of,
					0.20,
					1.0,
				)
			track.add(clapper(960.0, 0.12, 0.20, seed=track._seed()), beat + 3.0, beat_of, 0.0, 1.0)

	return track.finish(peak_dbfs=-12.0, rms_dbfs=-23.5, wet=0.12, reverb_decay=0.24)


def render_bgm_table() -> np.ndarray:
	"""134 BPM, 16 bars, 28.7 s. The table and the spectator view.

	The main remix: square lead and pipa in the first half, a full saw drop in the
	second, an octave bouncing bass under both, and a dance kit with clapper and
	pentatonic fills so a hand that lasts two minutes keeps moving.
	"""
	bpm, bars = 134.0, 16
	bar_seconds = 4.0 * 60.0 / bpm
	seconds = bars * bar_seconds
	track = Track(seconds, seconds, seed=3307)
	track.beats_per_second = bpm / 60.0
	beat_of = track.beats_per_second

	progression = [
		("D", "maj"), ("A", "maj"), ("B", "min"), ("F#", "min"),
		("G", "maj"), ("D", "maj"), ("E", "min"), ("A", "maj"),
		("G", "maj"), ("A", "maj"), ("D", "maj"), ("B", "min"),
		("E", "min"), ("A", "maj"), ("D", "maj"), ("A", "7"),
	]
	phrases = [
		parse_phrase(text, expected_beats=4.0)
		for text in (
			"F#5/0.25 A5/0.25 F#5/0.5 D5/0.5 A4/0.5 D5/0.25 E5/0.25 F#5/0.5 A5/0.5 ./0.5",
			"E5/0.25 A5/0.25 E5/0.5 C#5/0.5 A4/0.5 C#5/0.25 E5/0.25 F#5/0.5 E5/0.5 ./0.5",
			"D5/0.25 F#5/0.25 D5/0.5 B4/0.5 F#4/0.5 B4/0.25 D5/0.25 F#5/0.5 E5/0.5 D5/0.5",
			"C#5/0.5 F#5/0.5 A5/0.5 F#5/0.5 C#5/0.5 E5/0.5 F#5/0.5 ./0.5",
			"G5/0.25 B5/0.25 A5/0.25 G5/0.25 D5/0.5 B4/0.5 D5/0.5 G5/0.5 B5/0.5 A5/0.5",
			"A5/0.25 F#5/0.25 E5/0.25 D5/0.25 F#5/0.5 A5/0.5 F#5/0.5 D5/0.5 A4/0.5 D5/0.5",
			"E5/0.25 G5/0.25 B5/0.5 A5/0.5 G5/0.5 F#5/0.25 G5/0.25 E5/0.5 B4/0.5 E5/0.5",
			"A5/0.5 E5/0.5 C#5/0.5 E5/0.5 A5/0.25 B5/0.25 A5/0.5 ./1",
			"B5/0.5 G5/0.25 A5/0.25 B5/0.5 D6/0.5 B5/0.5 A5/0.5 G5/0.5 ./0.5",
			"A5/0.5 E5/0.25 F#5/0.25 A5/0.5 C#6/0.5 A5/0.5 F#5/0.5 E5/0.5 ./0.5",
			"D6/0.5 A5/0.25 B5/0.25 A5/0.5 F#5/0.5 D5/0.5 F#5/0.5 A5/0.5 F#5/0.5",
			"F#5/0.5 D5/0.25 E5/0.25 F#5/0.5 B5/0.5 A5/0.5 F#5/0.5 D5/0.5 ./0.5",
			"G5/0.5 E5/0.25 F#5/0.25 G5/0.5 B5/0.5 A5/0.5 G5/0.5 E5/0.5 B4/0.5",
			"A5/0.25 B5/0.25 A5/0.25 G5/0.25 E5/0.5 A5/0.5 C#6/0.5 A5/0.5 E5/0.5 ./0.5",
			"D6/0.5 A5/0.5 F#5/0.5 D5/0.5 E5/0.25 F#5/0.25 A5/0.5 F#5/0.5 D5/0.5",
			"E5/0.25 F#5/0.25 A5/0.5 G5/0.5 E5/0.5 C#5/0.5 E5/0.5 ./1",
		)
	]

	for bar in range(bars):
		root, quality = progression[bar]
		tones = chord_notes(root, quality, 3)
		beat = bar * 4.0
		drop = bar >= 8

		# Lead: square and pipa in the A section, saw over an octave pluck in the
		# drop. The gate is short on purpose; a legato lead smears the groove.
		for offset, note, length in phrases[bar]:
			note_seconds = min(length * 60.0 / bpm * 0.86, 0.42)
			track.add(
				synth_lead(
					midi_hz(note),
					note_seconds,
					0.44 if drop else 0.42,
					wave="saw" if drop else "square",
					brightness=1.28 if drop else 1.20,
					filter_decay=0.18 if drop else 0.14,
					detune_cents=9.0 if drop else 7.0,
					seed=track._seed(),
				),
				beat + offset,
				beat_of,
				0.06 if drop else 0.08,
				1.0,
			)
			if drop:
				if abs(offset) < 1e-6 or abs(offset - 2.0) < 1e-6:
					track.add(
						pluck(
							midi_hz(note - 12),
							note_seconds + 0.08,
							0.28,
							partials=11,
							decay=0.30,
							brightness=1.22,
							pick=0.13,
							seed=track._seed(),
						),
						beat + offset,
						beat_of,
						-0.16,
						1.0,
					)
			else:
				track.add(
					pluck(
						midi_hz(note),
						note_seconds + 0.10,
						0.28,
						partials=12,
						decay=0.32,
						brightness=1.22,
						pick=0.13,
						seed=track._seed(),
					),
					beat + offset,
					beat_of,
					-0.14,
					1.0,
				)

		for step, offset in enumerate((0.5, 1.5, 2.5, 3.5)):
			track.add(
				synth_chord_stab([midi_hz(n + 12) for n in tones], 0.14, 0.25, brightness=1.20, seed=track._seed()),
				beat + offset,
				beat_of,
				0.48 if step % 2 == 0 else -0.48,
				1.0,
			)

		if drop:
			track.add(
				pumped_pad(
					[midi_hz(n) for n in tones],
					bar_seconds + 0.04,
					bpm,
					0.19,
					duck_depth=0.72,
					seed=track._seed(),
				),
				beat,
				beat_of,
				0.0,
				1.0,
			)

		# Bass: eighth note octave bounce, the engine of the drop.
		for offset, interval in ((0.0, -12), (0.5, 0), (1.0, -12), (1.5, 0), (2.0, -5), (2.5, 0), (3.0, -12), (3.5, -5)):
			track.add(
				synth_bass(midi_hz(tones[0] + interval), 0.18, 0.19 if offset % 1.0 == 0.0 else 0.15, seed=track._seed()),
				beat + offset,
				beat_of,
				0.0,
				1.0,
				humanize=False,
			)

		# Full kit.
		for offset in (0.0, 1.0, 2.0, 3.0):
			track.add(synth_kick(0.20, 0.24, seed=track._seed()), beat + offset, beat_of, 0.0, 1.0, humanize=False)
		if bar % 4 == 3:
			track.add(synth_kick(0.14, 0.15, seed=track._seed()), beat + 3.75, beat_of, 0.0, 1.0, humanize=False)
		for offset in (1.0, 3.0):
			track.add(synth_snare(0.16, 0.38, seed=track._seed()), beat + offset, beat_of, 0.0, 1.0)
		for step in range(8):
			offset = step * 0.5
			if abs(offset - 3.5) < 1e-6:
				track.add(synth_hat(0.17, 0.30, open_hat=True, seed=track._seed()), beat + offset, beat_of, -0.22, 1.0)
				continue
			track.add(
				synth_hat(0.05, 0.29 if step % 2 else 0.20, seed=track._seed()),
				beat + offset,
				beat_of,
				-0.30 if step % 4 < 2 else 0.30,
				1.0,
			)
		if drop:
			for offset in (0.75, 1.75, 2.75, 3.75):
				track.add(synth_hat(0.04, 0.17, seed=track._seed()), beat + offset, beat_of, 0.36, 1.0)
		for offset, frequency, position in ((0.75, 1520.0, -0.50), (2.25, 1380.0, 0.50)):
			track.add(woodblock(frequency, 0.08, 0.13, seed=track._seed()), beat + offset, beat_of, position, 1.0)

		if bar % 4 == 3:
			# Clapper and a pentatonic pickup, placed after the last note of the phrase
			# so the fill never covers a held top note.
			track.add(clapper(960.0, 0.12, 0.20, seed=track._seed()), beat + 3.0, beat_of, 0.0, 1.0)
			track.add(clapper(760.0, 0.12, 0.14, seed=track._seed()), beat + 3.5, beat_of, 0.0, 1.0)
			start = max(3.0, phrase_end(phrases[bar]))
			for index, note in enumerate((74, 76, 78, 81, 83, 86)):
				position = start + index * 0.25
				if position >= 4.0 - 1e-6:
					break
				track.add(
					pluck(
						midi_hz(note),
						0.12,
						0.16 + 0.02 * index,
						partials=8,
						decay=0.22,
						brightness=1.25,
						pick=0.12,
						seed=track._seed(),
					),
					beat + position,
					beat_of,
					0.20,
					1.0,
				)

		# A snare roll into the drop, and a bronze sparkle on the two downbeats that
		# open a section.
		if bar in (7, 15):
			for step, offset in enumerate((3.0, 3.25, 3.5, 3.75)):
				track.add(synth_snare(0.12, 0.24 + 0.03 * step, seed=track._seed()), beat + offset, beat_of, 0.10, 1.0)
		if bar in (0, 8):
			track.add(chime(midi_hz(86), 0.9, 0.22, seed=track._seed()), beat, beat_of, 0.30, 1.0)

	return track.finish(peak_dbfs=-11.5, rms_dbfs=-22.5, wet=0.10, reverb_decay=0.22)


def render_bgm_calm_midi() -> np.ndarray:
	"""118 BPM, 16 bars, 32.5 s. The skin room and the card code room, MIDI.

	The classic arrangement of the calm room: a marimba states the tune over an
	oom-pah piano, then the pizzicato strings answer it. No electronics at all, so
	a player who has heard the remix gets a different reading of the same room.
	"""
	bpm, bars = 118.0, 16
	bar_seconds = 4.0 * 60.0 / bpm
	seconds = bars * bar_seconds
	track = Track(seconds, seconds, seed=4409)
	track.beats_per_second = bpm / 60.0
	beat_of = track.beats_per_second

	progression = [
		("D", "maj"), ("G", "maj"), ("A", "maj"), ("D", "maj"),
		("B", "min"), ("E", "min"), ("A", "maj"), ("D", "maj"),
		("G", "maj"), ("D", "maj"), ("E", "min"), ("A", "maj"),
		("D", "maj"), ("B", "min"), ("E", "min"), ("A", "7"),
	]
	phrases = [
		parse_phrase(text, expected_beats=4.0)
		for text in (
			"A4/0.5 D5/0.5 F#5/0.5 E5/0.5 D5/0.5 A4/0.5 F#4/0.5 ./0.5",
			"B4/0.5 D5/0.5 G5/0.5 F#5/0.5 D5/0.5 B4/0.5 G4/0.5 ./0.5",
			"C#5/0.5 E5/0.5 A5/0.5 G5/0.5 E5/0.5 C#5/0.5 A4/0.5 ./0.5",
			"D5/0.5 F#5/0.5 A5/0.5 F#5/0.5 D5/1 ./1",
			"F#5/0.5 D5/0.5 B4/0.5 D5/0.5 F#5/0.5 E5/0.5 D5/0.5 B4/0.5",
			"E5/0.5 G5/0.5 B5/0.5 G5/0.5 E5/0.5 D5/0.5 B4/0.5 ./0.5",
			"C#5/0.5 E5/0.5 G5/0.5 F#5/0.5 E5/0.5 D5/0.5 C#5/0.5 E5/0.5",
			"D5/0.5 E5/0.5 F#5/0.5 A5/0.5 D5/1 ./1",
			"G5/0.5 B5/0.5 A5/0.5 G5/0.5 D5/0.5 E5/0.5 G5/0.5 ./0.5",
			"F#5/0.5 A5/0.5 F#5/0.5 D5/0.5 A4/0.5 D5/0.5 F#5/0.5 ./0.5",
			"G5/0.5 F#5/0.5 E5/0.5 B4/0.5 E5/0.5 G5/0.5 B5/0.5 ./0.5",
			"A5/0.5 G5/0.5 E5/0.5 C#5/0.5 E5/0.5 A5/0.5 ./1",
			"F#5/0.5 D5/0.5 A4/0.5 D5/0.5 F#5/0.5 A5/0.5 F#5/0.5 D5/0.5",
			"D5/0.5 B4/0.5 F#4/0.5 B4/0.5 D5/0.5 F#5/0.5 D5/0.5 B4/0.5",
			"E5/0.5 G5/0.5 B5/0.5 A5/0.5 G5/0.5 F#5/0.5 E5/0.5 D5/0.5",
			"C#5/0.5 E5/0.5 G5/0.5 E5/0.5 A4/0.5 C#5/0.5 ./1",
		)
	]

	for bar in range(bars):
		root, quality = progression[bar]
		tones = chord_notes(root, quality, 3)
		beat = bar * 4.0
		lift = bar >= 8

		# The tune changes instrument at the halfway point: marimba, then pizzicato
		# doubled by the piano, so the second half reads as the same melody played
		# by a different section of the band.
		for offset, note, length in phrases[bar]:
			note_seconds = min(length * 60.0 / bpm * 0.92, 0.60)
			if lift:
				track.add(
					midi_pizzicato(midi_hz(note), note_seconds, 0.34, decay=0.17, brightness=1.05, seed=track._seed()),
					beat + offset, beat_of, 0.05, 1.0,
				)
				track.add(
					midi_piano(midi_hz(note), note_seconds + 0.10, 0.20, brightness=1.0, decay=0.55, seed=track._seed()),
					beat + offset, beat_of, -0.22, 1.0,
				)
			else:
				track.add(
					midi_marimba(midi_hz(note), note_seconds + 0.12, 0.36, decay=0.26, seed=track._seed()),
					beat + offset, beat_of, 0.05, 1.0,
				)

		# Oom-pah: the piano answers the beat with a short triad, which is the
		# cheapest way to make a MIDI arrangement sound like a band.
		for offset in (1.0, 3.0):
			for index, tone in enumerate(tones[:3]):
				track.add(
					midi_piano(midi_hz(tone + 12), 0.24, 0.13, brightness=0.95, decay=0.30, seed=track._seed()),
					beat + offset + index * 0.006, beat_of, 0.34 - 0.10 * index, 1.0,
				)
		if bar % 2 == 1:
			track.add(
				midi_piano(midi_hz(tones[0] + 12), 0.18, 0.09, brightness=0.92, decay=0.24, seed=track._seed()),
				beat + 2.5, beat_of, 0.30, 1.0,
			)

		# Walking bass: root, fifth, root an octave down. Three notes are enough at
		# this tempo and leave the low end clear for the piano.
		for offset, interval, velocity in ((0.0, -12, 0.30), (2.0, -5, 0.24), (3.5, -12, 0.20)):
			track.add(
				midi_bass(midi_hz(tones[0] + interval), 0.40, velocity, seed=track._seed()),
				beat + offset, beat_of, 0.0, 1.0, humanize=False,
			)

		# The kit is deliberately sparse: a kick, a rim and a shaker.
		for offset in (0.0, 2.0):
			track.add(midi_drum_kick(0.16, 0.34, seed=track._seed()), beat + offset, beat_of, 0.0, 1.0, humanize=False)
		for offset in (1.0, 3.0):
			track.add(midi_rim(0.06, 0.26, seed=track._seed()), beat + offset, beat_of, -0.20, 1.0)
		for step in range(8):
			track.add(
				midi_shaker(0.045, 0.13 if step % 2 else 0.09, seed=track._seed()),
				beat + step * 0.5, beat_of, -0.32 if step % 4 < 2 else 0.32, 1.0,
			)
		if bar % 4 == 0:
			track.add(midi_triangle(0.40, 0.14, seed=track._seed()), beat, beat_of, 0.40, 1.0)

	return track.finish(peak_dbfs=-12.5, rms_dbfs=-25.0, wet=0.11, reverb_decay=0.22)


def render_bgm_lobby_midi() -> np.ndarray:
	"""128 BPM, 16 bars, 30.0 s. The lobby, as a MIDI band.

	A stride piano leads the first half with a cheeky pizzicato answer; the second
	half hands the tune to the brass while an accordion chops the chords. Walking
	bass and a light kit hold it together. This is the arrangement the classic
	casual card game sound is remembered for.
	"""
	bpm, bars = 128.0, 16
	bar_seconds = 4.0 * 60.0 / bpm
	seconds = bars * bar_seconds
	track = Track(seconds, seconds, seed=5513)
	track.beats_per_second = bpm / 60.0
	beat_of = track.beats_per_second

	progression = [
		("D", "maj"), ("A", "maj"), ("D", "maj"), ("G", "maj"),
		("D", "maj"), ("B", "min"), ("E", "maj"), ("A", "7"),
		("G", "maj"), ("A", "maj"), ("F#", "min"), ("B", "min"),
		("E", "min"), ("A", "7"), ("D", "maj"), ("A", "7"),
	]
	phrases = [
		parse_phrase(text, expected_beats=4.0)
		for text in (
			"F#5/0.25 G5/0.25 A5/0.5 F#5/0.5 D5/0.5 A4/0.5 D5/0.5 F#5/0.5 ./0.5",
			"E5/0.25 F#5/0.25 G5/0.5 E5/0.5 C#5/0.5 A4/0.5 C#5/0.5 E5/0.5 ./0.5",
			"D5/0.25 E5/0.25 F#5/0.5 A5/0.5 D6/0.5 A5/0.5 F#5/0.5 D5/0.5 ./0.5",
			"B5/0.5 G5/0.5 D5/0.5 B4/0.5 G5/0.5 F#5/0.5 D5/1",
			"A5/0.5 F#5/0.25 G5/0.25 A5/0.5 D5/0.5 F#5/0.5 A5/0.5 F#5/0.5 ./0.5",
			"F#5/0.5 D5/0.25 E5/0.25 F#5/0.5 B4/0.5 D5/0.5 F#5/0.5 D5/0.5 ./0.5",
			"G#5/0.5 B5/0.5 G#5/0.5 E5/0.5 B4/0.5 E5/0.5 G#5/0.5 B5/0.5",
			"A5/0.5 G5/0.5 E5/0.5 C#5/0.5 A4/0.5 C#5/0.5 ./1",
			"B5/0.5 G5/0.25 A5/0.25 B5/0.5 D6/0.5 B5/0.5 G5/0.5 D5/0.5 ./0.5",
			"A5/0.5 E5/0.25 F#5/0.25 A5/0.5 C#6/0.5 A5/0.5 E5/0.5 C#5/0.5 ./0.5",
			"A5/0.5 F#5/0.5 C#5/0.5 F#5/0.5 A5/0.25 B5/0.25 A5/0.5 F#5/0.5 ./0.5",
			"F#5/0.5 D5/0.5 B4/0.5 D5/0.5 F#5/0.5 B5/0.5 F#5/1",
			"G5/0.25 A5/0.25 B5/0.5 G5/0.5 E5/0.5 B4/0.5 E5/0.5 G5/0.5 B5/0.5",
			"A5/0.25 B5/0.25 A5/0.5 G5/0.5 E5/0.5 C#5/0.5 E5/0.5 G5/0.5 E5/0.5",
			"F#5/0.5 A5/0.5 D6/0.5 A5/0.5 F#5/0.5 D5/0.5 A4/0.5 D5/0.5",
			"E5/0.5 G5/0.5 F#5/0.5 E5/0.5 C#5/0.5 E5/0.5 ./1",
		)
	]

	for bar in range(bars):
		root, quality = progression[bar]
		tones = chord_notes(root, quality, 3)
		beat = bar * 4.0
		lift = bar >= 8

		for offset, note, length in phrases[bar]:
			note_seconds = min(length * 60.0 / bpm * 0.90, 0.48)
			if lift:
				track.add(
					midi_brass(midi_hz(note), note_seconds, 0.32, brightness=1.05, seed=track._seed()),
					beat + offset, beat_of, 0.04, 1.0,
				)
				track.add(
					midi_piano(midi_hz(note), note_seconds + 0.08, 0.20, brightness=1.02, decay=0.48, seed=track._seed()),
					beat + offset, beat_of, -0.20, 1.0,
				)
			else:
				track.add(
					midi_piano(midi_hz(note), note_seconds + 0.14, 0.34, brightness=1.05, decay=0.60, seed=track._seed()),
					beat + offset, beat_of, 0.04, 1.0,
				)
			# The pizzicato answers on the off eighth of every note pair: the cheeky
			# counter line that makes a stride arrangement bounce.
			if not lift and abs(offset % 1.0 - 0.5) < 1e-6:
				track.add(
					midi_pizzicato(midi_hz(note - 12), 0.14, 0.18, decay=0.14, brightness=1.10, seed=track._seed()),
					beat + offset, beat_of, -0.30, 1.0,
				)

		# Stride left hand: the chord on 1 and 3, the bass note between them.
		for offset in (1.0, 3.0):
			for index, tone in enumerate(tones[:3]):
				track.add(
					midi_piano(midi_hz(tone + 12), 0.26, 0.14, brightness=0.98, decay=0.34, seed=track._seed()),
					beat + offset + index * 0.005, beat_of, 0.36 - 0.10 * index, 1.0,
				)
		if lift:
			for offset in (0.0, 2.0):
				track.add(
					midi_accordion(midi_hz(tones[0] + 12), bar_seconds * 0.45, 0.12, seed=track._seed()),
					beat + offset, beat_of, -0.34, 1.0,
				)

		# Walking bass: every beat a different chord tone, which is the other half
		# of the stride feel.
		walk = [tones[0] - 12, tones[1] - 12, tones[2] - 12, tones[0] - 5]
		for step, note in enumerate(walk):
			track.add(
				midi_bass(midi_hz(note), 0.34, 0.30 if step % 2 == 0 else 0.24, seed=track._seed()),
				beat + step, beat_of, 0.0, 1.0, humanize=False,
			)

		for offset in (0.0, 2.0):
			track.add(midi_drum_kick(0.16, 0.34, seed=track._seed()), beat + offset, beat_of, 0.0, 1.0, humanize=False)
		if bar % 2 == 1:
			track.add(midi_drum_kick(0.13, 0.20, seed=track._seed()), beat + 2.5, beat_of, 0.0, 1.0, humanize=False)
		for offset in (1.0, 3.0):
			track.add(midi_drum_snare(0.14, 0.30, brush=True, seed=track._seed()), beat + offset, beat_of, -0.06, 1.0)
		if bar in (7, 15):
			for step, offset in enumerate((3.25, 3.5, 3.75)):
				track.add(midi_drum_snare(0.11, 0.18 + 0.03 * step, seed=track._seed()), beat + offset, beat_of, 0.10, 1.0)
		for step in range(8):
			track.add(
				midi_shaker(0.045, 0.15 if step % 2 else 0.10, seed=track._seed()),
				beat + step * 0.5, beat_of, -0.34 if step % 4 < 2 else 0.34, 1.0,
			)
		for offset in (0.75, 2.75):
			track.add(woodblock(1720.0, 0.06, 0.10, seed=track._seed()), beat + offset, beat_of, 0.52, 1.0)
		if bar in (0, 8):
			track.add(midi_triangle(0.42, 0.16, seed=track._seed()), beat, beat_of, 0.42, 1.0)

	return track.finish(peak_dbfs=-12.0, rms_dbfs=-23.5, wet=0.10, reverb_decay=0.20)


def render_bgm_table_midi() -> np.ndarray:
	"""138 BPM, 16 bars, 27.8 s. The table and the spectator view, as a MIDI band.

	The fastest of the three MIDI arrangements: pizzicato and piano trade the tune
	in the first half, the brass takes it in the second, and the rhythm section is
	a walking bass plus a light kit with a clapper fill every fourth bar. This is
	the one that has to survive a two minute hand without tiring.
	"""
	bpm, bars = 138.0, 16
	bar_seconds = 4.0 * 60.0 / bpm
	seconds = bars * bar_seconds
	track = Track(seconds, seconds, seed=6619)
	track.beats_per_second = bpm / 60.0
	beat_of = track.beats_per_second

	progression = [
		("D", "maj"), ("A", "maj"), ("D", "maj"), ("G", "maj"),
		("D", "maj"), ("A", "maj"), ("B", "min"), ("A", "7"),
		("G", "maj"), ("D", "maj"), ("E", "maj"), ("A", "7"),
		("G", "maj"), ("A", "maj"), ("D", "maj"), ("A", "7"),
	]
	phrases = [
		parse_phrase(text, expected_beats=4.0)
		for text in (
			"D5/0.25 F#5/0.25 A5/0.25 F#5/0.25 D5/0.5 A4/0.5 D5/0.25 E5/0.25 F#5/0.5 A5/0.5 ./0.5",
			"C#5/0.25 E5/0.25 A5/0.25 E5/0.25 C#5/0.5 A4/0.5 C#5/0.25 D5/0.25 E5/0.5 A5/0.5 ./0.5",
			"F#5/0.25 A5/0.25 D6/0.5 A5/0.5 F#5/0.5 D5/0.25 E5/0.25 F#5/0.5 D5/0.5 A4/0.5",
			"G5/0.25 B5/0.25 D6/0.5 B5/0.5 G5/0.5 D5/0.5 G5/0.5 B5/0.5 ./0.5",
			"A5/0.25 F#5/0.25 D5/0.25 F#5/0.25 A5/0.5 D6/0.5 B5/0.25 A5/0.25 F#5/0.5 D5/0.5 ./0.5",
			"E5/0.25 A5/0.25 C#6/0.5 A5/0.5 E5/0.5 C#5/0.25 E5/0.25 A5/0.5 E5/0.5 ./0.5",
			"B5/0.25 F#5/0.25 D5/0.25 F#5/0.25 B5/0.5 F#5/0.5 D5/0.25 E5/0.25 F#5/0.5 D5/0.5 B4/0.5",
			"A5/0.25 G5/0.25 E5/0.5 C#5/0.5 E5/0.5 A5/0.25 B5/0.25 A5/0.5 ./1",
			"B5/0.5 D6/0.25 B5/0.25 G5/0.5 D5/0.5 G5/0.25 A5/0.25 B5/0.5 D6/0.5 ./0.5",
			"A5/0.5 D6/0.25 A5/0.25 F#5/0.5 D5/0.5 F#5/0.25 G5/0.25 A5/0.5 D6/0.5 ./0.5",
			"B5/0.5 G#5/0.25 A5/0.25 B5/0.5 E5/0.5 G#5/0.25 A5/0.25 B5/0.5 G#5/0.5 E5/0.5",
			"A5/0.25 B5/0.25 C#6/0.5 A5/0.5 G5/0.5 E5/0.5 C#5/0.5 A4/0.5 ./0.5",
			"G5/0.25 A5/0.25 B5/0.25 D6/0.25 B5/0.5 G5/0.5 D5/0.25 G5/0.25 B5/0.5 A5/0.5 G5/0.5",
			"A5/0.25 G5/0.25 E5/0.25 C#5/0.25 E5/0.5 A5/0.5 C#6/0.25 B5/0.25 A5/0.5 E5/0.5 ./0.5",
			"D6/0.5 A5/0.25 B5/0.25 A5/0.5 F#5/0.5 D5/0.25 F#5/0.25 A5/0.5 F#5/0.5 D5/0.5",
			"E5/0.25 G5/0.25 A5/0.5 G5/0.5 E5/0.5 C#5/0.5 E5/0.5 ./1",
		)
	]

	for bar in range(bars):
		root, quality = progression[bar]
		tones = chord_notes(root, quality, 3)
		beat = bar * 4.0
		lift = bar >= 8

		for offset, note, length in phrases[bar]:
			note_seconds = min(length * 60.0 / bpm * 0.88, 0.42)
			if lift:
				track.add(
					midi_brass(midi_hz(note), note_seconds, 0.34, brightness=1.10, seed=track._seed()),
					beat + offset, beat_of, 0.04, 1.0,
				)
				track.add(
					midi_piano(midi_hz(note), note_seconds + 0.08, 0.22, brightness=1.05, decay=0.45, seed=track._seed()),
					beat + offset, beat_of, -0.22, 1.0,
				)
			else:
				track.add(
					midi_pizzicato(midi_hz(note), note_seconds + 0.06, 0.34, decay=0.15, brightness=1.12, seed=track._seed()),
					beat + offset, beat_of, 0.06, 1.0,
				)
				track.add(
					midi_piano(midi_hz(note), note_seconds + 0.12, 0.24, brightness=1.05, decay=0.45, seed=track._seed()),
					beat + offset, beat_of, -0.28, 1.0,
				)
			if not lift and abs(offset % 4.0) < 1e-6:
				track.add(
					midi_brass(midi_hz(tones[0] + 12), 0.18, 0.14, brightness=1.05, seed=track._seed()),
					beat + offset, beat_of, 0.30, 1.0,
				)

		# Ragtime offbeat stabs: the chord lands where the melody leaves a hole.
		for step, offset in enumerate((0.5, 1.5, 2.5, 3.5)):
			for index, tone in enumerate(tones[:3]):
				track.add(
					midi_piano(midi_hz(tone + 12), 0.20, 0.13, brightness=1.02, decay=0.28, seed=track._seed()),
					beat + offset + index * 0.005, beat_of, (0.46 if step % 2 == 0 else -0.46) * (1.0 if index % 2 == 0 else 0.7), 1.0,
				)
			if step % 2 == 0:
				track.add(
					midi_marimba(midi_hz(tones[2] + 12), 0.16, 0.16, decay=0.20, seed=track._seed()),
					beat + offset, beat_of, -0.44, 1.0,
				)
		if lift:
			for offset in (0.5, 1.5, 2.5, 3.5):
				track.add(
					midi_accordion(midi_hz(tones[0] + 12), 0.20, 0.13, seed=track._seed()),
					beat + offset, beat_of, 0.30, 1.0,
				)

		# Walking bass with a pickup into the next bar on odd bars.
		walk = [tones[0] - 12, tones[1] - 12, tones[2] - 12, tones[0] - 5]
		for step, note in enumerate(walk):
			track.add(
				midi_bass(midi_hz(note), 0.30, 0.30 if step % 2 == 0 else 0.24, seed=track._seed()),
				beat + step, beat_of, 0.0, 1.0, humanize=False,
			)
		if bar % 2 == 1:
			track.add(midi_bass(midi_hz(tones[1] - 12), 0.18, 0.20, seed=track._seed()), beat + 3.5, beat_of, 0.0, 1.0, humanize=False)

		for offset in (0.0, 2.0):
			track.add(midi_drum_kick(0.16, 0.36, seed=track._seed()), beat + offset, beat_of, 0.0, 1.0, humanize=False)
		track.add(
			midi_drum_kick(0.13, 0.22, seed=track._seed()),
			beat + (2.5 if bar % 2 == 0 else 3.5), beat_of, 0.0, 1.0, humanize=False,
		)
		for offset in (1.0, 3.0):
			track.add(midi_drum_snare(0.14, 0.32, brush=False, seed=track._seed()), beat + offset, beat_of, -0.06, 1.0)
		if bar in (7, 15):
			for step, offset in enumerate((3.0, 3.25, 3.5, 3.75)):
				track.add(midi_drum_snare(0.11, 0.18 + 0.04 * step, seed=track._seed()), beat + offset, beat_of, 0.12, 1.0)
		for step in range(8):
			track.add(
				midi_shaker(0.045, 0.16 if step % 2 else 0.11, seed=track._seed()),
				beat + step * 0.5, beat_of, -0.36 if step % 4 < 2 else 0.36, 1.0,
			)
		if lift:
			for step in range(4):
				track.add(
					midi_shaker(0.035, 0.09, seed=track._seed()),
					beat + 0.25 + step, beat_of, 0.38, 1.0,
				)
		for offset, frequency, position in ((0.75, 1620.0, -0.52), (2.25, 1460.0, 0.52)):
			track.add(woodblock(frequency, 0.07, 0.11, seed=track._seed()), beat + offset, beat_of, position, 1.0)

		if bar % 4 == 3:
			track.add(clapper(980.0, 0.12, 0.16, seed=track._seed()), beat + 3.0, beat_of, 0.0, 1.0)
			# The pickup run starts after the last note of the phrase, so the fill
			# never covers a sustained top note.
			start = max(3.0, phrase_end(phrases[bar]))
			for index, note in enumerate((74, 76, 78, 81, 83, 86)):
				position = start + index * 0.25
				if position >= 4.0 - 1e-6:
					break
				track.add(
					midi_marimba(midi_hz(note), 0.12, 0.18 + 0.02 * index, decay=0.18, seed=track._seed()),
					beat + position, beat_of, 0.24, 1.0,
				)
		if bar in (0, 4, 8, 12):
			track.add(midi_triangle(0.45, 0.16, seed=track._seed()), beat, beat_of, 0.42, 1.0)

	return track.finish(peak_dbfs=-11.5, rms_dbfs=-22.5, wet=0.09, reverb_decay=0.19)


# ---------------------------------------------------------------------------
# Event cues
# ---------------------------------------------------------------------------


def _place(events: list[tuple[float, np.ndarray, float, float]], total: float) -> np.ndarray:
	"""Sum (start seconds, mono, pan, gain) into one stereo buffer of `total` seconds."""
	buffer = np.zeros((int(total * RATE), 2))
	for start, mono, position, gain in events:
		offset = int(start * RATE)
		room = min(mono.shape[0], buffer.shape[0] - offset)
		buffer[offset : offset + room] += pan(mono, position)[:room] * gain
	return buffer


def _polish(buffer: np.ndarray, *, peak_dbfs: float, wet: float = 0.0, decay: float = 0.38, seed: int = 0) -> np.ndarray:
	"""Add the room tail, then hit the target peak. Every cue goes through this."""
	if wet > 0.0:
		buffer = buffer + room_reverb(buffer, seed=seed, seconds=0.95, wet=wet, decay=decay)
	peak = float(np.max(np.abs(buffer)))
	if peak <= 1e-9:
		raise SystemExit("a rendered cue is silent")
	return buffer * (10.0 ** (peak_dbfs / 20.0) / peak)


def cue_ui_click() -> np.ndarray:
	"""A dry wooden tick: the shortest gesture in the game."""
	events = [
		(0.000, woodblock(1560.0, 0.09, 0.85, seed=11), 0.0, 1.0),
		(0.000, woodblock(3120.0, 0.05, 0.30, seed=12), 0.15, 1.0),
	]
	return _polish(_place(events, 0.10), peak_dbfs=-5.0, seed=11)


def cue_card_select() -> np.ndarray:
	"""A card lifted clear of the fan: cloth transient plus a rising pluck."""
	events = [
		(0.000, card_snap(0.06, 0.55, seed=21), 0.0, 1.0),
		(0.006, pluck(midi_hz(78), 0.09, 0.42, partials=6, decay=0.12, pick=0.20, seed=22), 0.0, 1.0),
	]
	return _polish(_place(events, 0.11), peak_dbfs=-5.0, seed=21)


def cue_card_deselect() -> np.ndarray:
	"""The same card put back, a whole tone lower."""
	events = [
		(0.000, card_snap(0.06, 0.45, seed=31), 0.0, 1.0),
		(0.004, pluck(midi_hz(74), 0.10, 0.34, partials=6, decay=0.12, pick=0.20, seed=32), 0.0, 1.0),
	]
	return _polish(_place(events, 0.11), peak_dbfs=-5.0, seed=31)


def cue_ui_invalid() -> np.ndarray:
	"""Two dull wooden refusals a minor third apart, low and dry."""
	events = [
		(0.000, woodblock(430.0, 0.13, 0.75, seed=41), -0.10, 1.0),
		(0.085, woodblock(360.0, 0.15, 0.65, seed=42), 0.10, 1.0),
	]
	return _polish(_place(events, 0.24), peak_dbfs=-5.0, seed=41)


def cue_room_ready() -> np.ndarray:
	"""A rising three note bell, D F# A, once the resource list has settled."""
	events = []
	for index, note in enumerate((62, 66, 69)):
		events.append((index * 0.075, chime(midi_hz(note + 12), 0.42, 0.42 - 0.04 * index, seed=51 + index), (index - 1) * 0.28, 1.0))
	events.append((0.0, pad([midi_hz(62), midi_hz(66), midi_hz(69)], 0.5, 0.10, seed=54), 0.0, 1.0))
	return _polish(_place(events, 0.58), peak_dbfs=-3.5, wet=0.20, seed=51)


def cue_seat_join() -> np.ndarray:
	"""A chair taken: a soft thud and a bright two note greeting."""
	events = [
		(0.000, drum(120.0, 0.12, 0.30, seed=61), -0.05, 1.0),
		(0.010, pluck(midi_hz(74), 0.20, 0.40, decay=0.22, pick=0.18, seed=62), -0.15, 1.0),
		(0.075, pluck(midi_hz(78), 0.22, 0.36, decay=0.26, pick=0.18, seed=63), 0.15, 1.0),
	]
	return _polish(_place(events, 0.30), peak_dbfs=-5.0, seed=61)


def cue_seat_leave() -> np.ndarray:
	"""The greeting played backwards in pitch, and quieter."""
	events = [
		(0.000, drum(108.0, 0.12, 0.24, seed=71), -0.05, 1.0),
		(0.020, pluck(midi_hz(71), 0.18, 0.32, decay=0.20, pick=0.18, seed=72), 0.15, 1.0),
		(0.090, pluck(midi_hz(66), 0.22, 0.26, decay=0.24, pick=0.18, seed=73), -0.15, 1.0),
	]
	return _polish(_place(events, 0.28), peak_dbfs=-5.0, seed=71)


def cue_deal_shuffle() -> np.ndarray:
	"""A riffle, then the three hands being dealt out, seat by seat."""
	events: list[tuple[float, np.ndarray, float, float]] = [(0.000, card_rustle(0.42, 0.55, seed=81), 0.0, 1.0)]
	# Nine single cards, three per seat, panning across the three chairs so the
	# deal is audible as a movement rather than a lump of noise.
	for index in range(9):
		seat = index % 3
		events.append(
			(
				0.30 + index * 0.065,
				card_snap(0.06, 0.42, seed=82 + index),
				(-0.45, 0.0, 0.45)[seat],
				1.0,
			)
		)
	events.append((0.000, pad([midi_hz(50), midi_hz(57)], 0.85, 0.10, seed=95), 0.0, 1.0))
	return _polish(_place(events, 0.98), peak_dbfs=-3.5, seed=81)


def cue_bid(value: int) -> np.ndarray:
	"""A bid is a rising phrase; the higher it goes the brighter it ends."""
	table = {
		1: (62, [62], 0.30),
		2: (66, [62, 66], 0.38),
		3: (69, [62, 66, 69], 0.50),
	}
	top, notes, total = table[value]
	events = []
	for index, note in enumerate(notes):
		events.append(
			(
				index * 0.072,
				pluck(midi_hz(note + 12), 0.35, 0.44, partials=12, decay=0.45, pick=0.16, seed=91 + index),
				(index - 0.5) * 0.30,
				1.0,
			)
		)
	if value == 3:
		events.append((0.150, chime(midi_hz(top + 12), 0.34, 0.34, seed=95), 0.0, 1.0))
	return _polish(_place(events, total), peak_dbfs=-4.0, wet=0.10 if value == 3 else 0.0, seed=91)


def cue_bid_pass() -> np.ndarray:
	"""Two soft falling tones: no bid."""
	events = [
		(0.000, pluck(midi_hz(69), 0.16, 0.32, decay=0.18, pick=0.22, seed=101), 0.10, 1.0),
		(0.060, pluck(midi_hz(64), 0.18, 0.26, decay=0.20, pick=0.22, seed=102), -0.10, 1.0),
	]
	return _polish(_place(events, 0.22), peak_dbfs=-5.5, seed=101)


def cue_rob_landlord() -> np.ndarray:
	"""The three bottom cards are turned over and the landlord is crowned."""
	events: list[tuple[float, np.ndarray, float, float]] = [(0.000, card_rustle(0.30, 0.40, seed=111), -0.2, 1.0)]
	# A D major arpeggio climbing into the strike, so the cue lands on the tonic.
	for index, note in enumerate((50, 54, 57, 62, 66)):
		events.append(
			(
				0.020 + index * 0.042,
				pluck(midi_hz(note + 12), 0.30, 0.34, decay=0.40, pick=0.15, seed=112 + index),
				-0.45 + 0.22 * index,
				1.0,
			)
		)
	events.append((0.230, drum(88.0, 0.30, 0.45, seed=117), 0.0, 1.0))
	events.append((0.240, chime(midi_hz(81), 0.42, 0.34, seed=118), 0.15, 1.0))
	return _polish(_place(events, 0.68), peak_dbfs=-3.5, wet=0.20, seed=111)


def cue_double_stake() -> np.ndarray:
	"""Double: two bright chip-like wooden knocks a fifth apart."""
	events = [
		(0.000, woodblock(1180.0, 0.14, 0.55, seed=121), -0.25, 1.0),
		(0.060, woodblock(1770.0, 0.16, 0.45, seed=122), 0.25, 1.0),
		(0.060, chime(midi_hz(86), 0.28, 0.20, seed=123), 0.25, 1.0),
	]
	return _polish(_place(events, 0.42), peak_dbfs=-4.0, seed=121)


def cue_play_card() -> np.ndarray:
	"""One card onto felt, with the small body of the table under it."""
	events = [
		(0.000, card_snap(0.08, 0.80, seed=131), 0.05, 1.0),
		(0.000, drum(150.0, 0.10, 0.18, seed=132), 0.0, 1.0),
	]
	return _polish(_place(events, 0.16), peak_dbfs=-4.0, seed=131)


def cue_play_pass() -> np.ndarray:
	"""A tap on the table and a card going back to the fan."""
	events = [
		(0.000, woodblock(880.0, 0.10, 0.34, seed=141), -0.05, 1.0),
		(0.000, card_snap(0.05, 0.22, seed=142), 0.05, 1.0),
	]
	return _polish(_place(events, 0.18), peak_dbfs=-5.0, seed=141)


def cue_play_straight() -> np.ndarray:
	"""A glissando up the pentatonic scale: the cards leaving the hand in a line."""
	events: list[tuple[float, np.ndarray, float, float]] = []
	scale = [62, 64, 66, 69, 71, 74, 76]
	for index, note in enumerate(scale):
		events.append(
			(
				index * 0.052,
				pluck(midi_hz(note + 12), 0.28, 0.36, partials=12, decay=0.35, pick=0.14, seed=151 + index),
				-0.45 + 0.15 * index,
				1.0,
			)
		)
	events.append((0.000, card_rustle(0.35, 0.30, seed=160), 0.0, 1.0))
	return _polish(_place(events, 0.62), peak_dbfs=-3.5, wet=0.16, seed=151)


def cue_play_airplane() -> np.ndarray:
	"""A wider sweep than a straight, with the airplane's wings under it."""
	events: list[tuple[float, np.ndarray, float, float]] = [(0.000, card_rustle(0.55, 0.42, seed=171), 0.0, 1.0)]
	# Three trios in a row: each group of three notes is one airplane body, and the
	# run climbs a fourth overall.
	scale = [50, 50, 50, 57, 57, 57, 62, 62, 62, 66, 69, 74]
	for index, note in enumerate(scale):
		events.append(
			(
				index * 0.048,
				pluck(midi_hz(note + 12), 0.42, 0.26 + 0.02 * index, partials=14, decay=0.48, pick=0.13, seed=172 + index),
				-0.5 + 0.09 * index,
				1.0,
			)
		)
	events.append((0.230, chime(midi_hz(86), 0.55, 0.24, seed=190), 0.2, 1.0))
	return _polish(_place(events, 0.88), peak_dbfs=-3.5, wet=0.18, seed=171)


def cue_play_bomb() -> np.ndarray:
	"""Bomb: a drum, a bronze strike and a short noise blast. The loudest play cue."""
	events = [
		(0.000, drum(72.0, 0.55, 0.85, seed=191), 0.0, 1.0),
		(0.010, chime(midi_hz(74), 0.75, 0.52, seed=192), -0.20, 1.0),
		(0.010, chime(midi_hz(81), 0.60, 0.40, seed=193), 0.25, 1.0),
		(0.000, card_snap(0.20, 0.55, seed=194), 0.0, 1.0),
	]
	# A short low blast under the strike, band limited so it never turns into a hiss.
	n = int(0.22 * RATE)
	rng = np.random.default_rng(195)
	blast = rng.standard_normal(n) * np.exp(-np.arange(n) / (0.045 * RATE))
	b, a = butter(2, [60.0 / (RATE / 2), 900.0 / (RATE / 2)], btype="band")
	events.append((0.000, lfilter(b, a, blast), 0.0, 0.55))
	return _polish(_place(events, 1.20), peak_dbfs=-3.0, wet=0.22, decay=0.45, seed=191)


def cue_play_rocket() -> np.ndarray:
	"""Rocket: a rising whistle, then the bomb's strike with a full chord."""
	events: list[tuple[float, np.ndarray, float, float]] = []

	# The whistle: a band passed noise whose centre climbs from 320 Hz to 2.2 kHz.
	n = int(0.22 * RATE)
	rng = np.random.default_rng(200)
	noise = rng.standard_normal(n)
	sweep = np.zeros(n)
	block = 512
	for start in range(0, n, block):
		stop = min(start + block, n)
		centre = 320.0 * (2200.0 / 320.0) ** ((start + stop) / 2.0 / n)
		b, a = butter(2, [centre / (RATE / 2), min(0.95, centre * 2.4 / (RATE / 2))], btype="band")
		sweep[start:stop] = lfilter(b, a, noise)[start:stop]
	envelope = np.linspace(0.0, 1.0, n) ** 1.6
	events.append((0.000, sweep * envelope, 0.0, 0.55))

	events.append((0.220, drum(64.0, 0.75, 0.90, seed=201), 0.0, 1.0))
	events.append((0.240, chime(midi_hz(74), 1.0, 0.55, seed=202), -0.30, 1.0))
	events.append((0.240, chime(midi_hz(78), 0.95, 0.50, seed=203), 0.30, 1.0))
	events.append((0.300, drum(60.0, 0.80, 0.60, seed=204), 0.0, 1.0))
	for index, note in enumerate((62, 66, 69, 74, 78)):
		events.append(
			(
				0.340 + index * 0.028,
				pluck(midi_hz(note + 12), 0.75, 0.34, decay=0.85, pick=0.12, seed=205 + index),
				-0.5 + 0.25 * index,
				1.0,
			)
		)
	events.append((0.340, pad([midi_hz(n) for n in (50, 54, 57, 62, 66)], 1.05, 0.22, seed=211), 0.0, 1.0))
	return _polish(_place(events, 1.70), peak_dbfs=-3.0, wet=0.24, decay=0.50, seed=200)


def cue_turn_yours() -> np.ndarray:
	"""A clear two note call, bright but short so a fast table is not noisy."""
	events = [
		(0.000, pluck(midi_hz(81), 0.16, 0.42, decay=0.16, pick=0.16, seed=221), -0.12, 1.0),
		(0.070, chime(midi_hz(86), 0.28, 0.28, seed=222), 0.12, 1.0),
	]
	return _polish(_place(events, 0.26), peak_dbfs=-4.0, seed=221)


def cue_timer_tick() -> np.ndarray:
	"""One wooden click per remaining second."""
	events = [(0.000, woodblock(1960.0, 0.07, 0.38, seed=231), 0.0, 1.0)]
	return _polish(_place(events, 0.09), peak_dbfs=-5.0, seed=231)


def cue_spring_accent() -> np.ndarray:
	"""Spring or anti-spring: the stake doubles and the table says so."""
	events: list[tuple[float, np.ndarray, float, float]] = [(0.000, card_rustle(0.40, 0.35, seed=241), -0.15, 1.0)]
	for index, note in enumerate((62, 66, 69, 74, 78, 81)):
		events.append(
			(
				index * 0.042,
				pluck(midi_hz(note + 12), 0.42, 0.34, decay=0.50, pick=0.13, seed=242 + index),
				-0.45 + 0.18 * index,
				1.0,
			)
		)
	events.append((0.190, chime(midi_hz(86), 0.62, 0.36, seed=249), 0.0, 1.0))
	return _polish(_place(events, 0.95), peak_dbfs=-3.0, wet=0.22, decay=0.44, seed=241)


def cue_result_win() -> np.ndarray:
	"""The only cue where everything plays: a short pentatonic fanfare.

	The melody stays inside D4..D6 and the bass answers an octave below, so the
	fanfare is bright without the thin, piercing top the first draft had.
	"""
	events: list[tuple[float, np.ndarray, float, float]] = [
		(0.000, drum(84.0, 0.45, 0.55, seed=251), 0.0, 1.0),
		(0.000, pad([midi_hz(n) for n in (50, 54, 57, 62, 66)], 2.2, 0.20, seed=252), 0.0, 1.0),
	]
	fanfare = [(0.000, 74, 0.30), (0.110, 78, 0.30), (0.220, 81, 0.32), (0.360, 86, 0.55)]
	for index, (start, note, length) in enumerate(fanfare):
		events.append((start, pluck(midi_hz(note), length + 0.45, 0.48, decay=0.60, pick=0.14, seed=253 + index), 0.0, 1.0))
	# The answer phrase drops back into the middle of the instrument, so the two
	# halves of the fanfare do not sound like the same voice twice.
	for index, note in enumerate((81, 78, 74, 78)):
		events.append((0.520 + index * 0.105, chime(midi_hz(note - 12), 0.70, 0.28, seed=260 + index), -0.35 + 0.23 * index, 1.0))
	events.append((0.900, drum(72.0, 0.55, 0.40, seed=265), 0.0, 1.0))
	events.append((0.900, chime(midi_hz(86), 0.95, 0.32, seed=266), 0.0, 1.0))
	for index, note in enumerate((62, 66, 69, 74)):
		events.append((0.900, pluck(midi_hz(note), 1.1, 0.30, decay=1.0, pick=0.18, seed=267 + index), -0.4 + 0.27 * index, 1.0))
	events.append((0.000, bass(midi_hz(38), 1.6, 0.30, seed=271), 0.0, 1.0))
	return _polish(_place(events, 2.45), peak_dbfs=-3.0, wet=0.24, decay=0.52, seed=251)


def cue_result_lose() -> np.ndarray:
	"""A soft, good humoured descent: losing a hand is not a tragedy.

	B4 A4 F#4 E4 D4 over a B minor pad, resolving on the tonic an octave below
	the melody, which is the relative minor answer to the win fanfare.
	"""
	events: list[tuple[float, np.ndarray, float, float]] = [
		(0.000, pad([midi_hz(n) for n in (47, 50, 54, 57)], 1.9, 0.20, seed=272), 0.0, 1.0),
	]
	for index, note in enumerate((71, 69, 66, 64, 62)):
		events.append(
			(
				0.030 + index * 0.150,
				pluck(midi_hz(note), 0.55, 0.36, decay=0.60, pick=0.18, seed=273 + index),
				0.25 - 0.13 * index,
				1.0,
			)
		)
	events.append((0.760, woodblock(520.0, 0.22, 0.20, seed=279), 0.0, 1.0))
	events.append((0.820, bass(midi_hz(38), 1.0, 0.34, seed=280), 0.0, 1.0))
	return _polish(_place(events, 1.95), peak_dbfs=-3.0, wet=0.22, decay=0.48, seed=272)


# ---------------------------------------------------------------------------
# Assembly
# ---------------------------------------------------------------------------

# Every sound is rendered as stereo and encoded as mono unless it is listed here:
# the small UI and card cues have no meaningful stereo image, and a mono stream
# is both smaller and immune to the phantom centre drifting.
STEREO_SOUNDS = {
	"bgm_calm",
	"bgm_lobby",
	"bgm_table",
	"bgm_calm_midi",
	"bgm_lobby_midi",
	"bgm_table_midi",
	"play_bomb",
	"play_rocket",
	"spring_accent",
	"result_win",
	"result_lose",
}

# name -> (renderer, bitrate, loops)
RENDERERS = {
	"bgm_calm": (render_bgm_calm, 32000, True),
	"bgm_lobby": (render_bgm_lobby, 36000, True),
	"bgm_table": (render_bgm_table, 40000, True),
	"bgm_calm_midi": (render_bgm_calm_midi, 32000, True),
	"bgm_lobby_midi": (render_bgm_lobby_midi, 36000, True),
	"bgm_table_midi": (render_bgm_table_midi, 40000, True),
	"ui_click": (cue_ui_click, 24000, False),
	"card_select": (cue_card_select, 24000, False),
	"card_deselect": (cue_card_deselect, 24000, False),
	"ui_invalid": (cue_ui_invalid, 24000, False),
	"room_ready": (cue_room_ready, 32000, False),
	"seat_join": (cue_seat_join, 24000, False),
	"seat_leave": (cue_seat_leave, 24000, False),
	"deal_shuffle": (cue_deal_shuffle, 32000, False),
	"bid_1": (lambda: cue_bid(1), 24000, False),
	"bid_2": (lambda: cue_bid(2), 24000, False),
	"bid_3": (lambda: cue_bid(3), 32000, False),
	"bid_pass": (cue_bid_pass, 24000, False),
	"rob_landlord": (cue_rob_landlord, 32000, False),
	"double_stake": (cue_double_stake, 24000, False),
	"play_card": (cue_play_card, 24000, False),
	"play_pass": (cue_play_pass, 24000, False),
	"play_straight": (cue_play_straight, 32000, False),
	"play_airplane": (cue_play_airplane, 36000, False),
	"play_bomb": (cue_play_bomb, 48000, False),
	"play_rocket": (cue_play_rocket, 56000, False),
	"turn_yours": (cue_turn_yours, 28000, False),
	"timer_tick": (cue_timer_tick, 20000, False),
	"spring_accent": (cue_spring_accent, 40000, False),
	"result_win": (cue_result_win, 48000, False),
	"result_lose": (cue_result_lose, 40000, False),
}


def main() -> int:
	parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	parser.add_argument("--out-dir", default=str(DEFAULT_OUT_DIR), help="where the .opus files are written")
	parser.add_argument("--only", default="", help="render a single sound by name, for a quick audition")
	parser.add_argument("--verbose", action="store_true", help="print one line per rendered sound")
	args = parser.parse_args()

	expected = list(make_map.SOUND_MANIFEST)
	missing = [name for name in expected if name not in RENDERERS]
	extra = [name for name in RENDERERS if name not in expected]
	if missing or extra:
		raise SystemExit(f"renderer/manifest mismatch: missing {missing} extra {extra}")
	if not STEREO_SOUNDS <= set(expected):
		raise SystemExit(f"stereo set names unknown sounds: {sorted(STEREO_SOUNDS - set(expected))}")

	toolkit = OpusToolkit()
	print(toolkit.version)
	out_dir = pathlib.Path(args.out_dir)
	out_dir.mkdir(parents=True, exist_ok=True)

	total = 0
	rendered = 0
	for name in expected:
		if args.only and args.only != name:
			continue
		renderer, bitrate, loops = RENDERERS[name]
		buffer = renderer()
		samples, frames_channels = buffer.shape
		if frames_channels != 2:
			raise SystemExit(f"{name}: renderer returned {frames_channels} channels")
		channels = 2 if name in STEREO_SOUNDS else 1
		if channels == 1:
			buffer = buffer.mean(axis=1, keepdims=True)
		comments = [b"LOOP_START=0"] if loops else []
		blob = toolkit.encode(buffer, channels, bitrate, comments)
		decoded, peak = toolkit.verify(blob, name, channels, samples)
		path = out_dir / f"{name}.opus"
		path.write_bytes(blob)
		total += len(blob)
		rendered += 1
		peak_dbfs = 20.0 * math.log10(max(peak / 32768.0, 1e-9))
		if args.verbose or args.only:
			print(
				f"{name:15s} {samples / RATE:5.2f}s {samples:7d} frames {len(blob):7d} B "
				f"{channels} ch {bitrate // 1000:2d} kbps peak {peak_dbfs:6.2f} dBFS decoded {decoded}"
			)

	print(f"{rendered} sounds, {total} bytes in {out_dir}")
	return 0


if __name__ == "__main__":
	raise SystemExit(main())
