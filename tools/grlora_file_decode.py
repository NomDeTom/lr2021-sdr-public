#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode a LoRa IQ recording with gr-lora_sdr.

Run this with a Python environment that provides GNU Radio and gr-lora_sdr.
Input is an IQ8 (int8 I,Q) or IQ16 (CS16 LE) file, converted
to complex64 and fed to gr-lora_sdr's LoRa RX chain at the file's own sample rate
(which must be an integer multiple of the bandwidth).
"""
import argparse
import os
import sys
import tempfile

import numpy as np

try:
    from gnuradio import gr, blocks
    import pmt
    from gnuradio import lora_sdr
except ImportError as exc:  # pragma: no cover - environment guard
    sys.exit(f'gr-lora_sdr not importable: {exc}')


class MessageSink(gr.sync_block):
    def __init__(self):
        gr.sync_block.__init__(self, name='message_sink', in_sig=[], out_sig=[])
        self.message_port_register_in(pmt.intern('in'))
        self.set_msg_handler(pmt.intern('in'), self.handle)
        self.messages = []

    def handle(self, msg):
        try:
            text = pmt.symbol_to_string(msg)
        except Exception:
            # Non-UTF-8 payload: a serialised symbol is 0x02, 2-byte length, then the raw bytes.
            raw = pmt.serialize_str(msg)
            text = 'hex ' + (raw[3:] if raw[:1] == b'\x02' else raw).hex(' ')
        self.messages.append(text)
        print(f'RX {text}', flush=True)


def load(path, fmt, fs, start, duration):
    raw = np.fromfile(path, dtype=np.int8 if fmt == 'iq8' else '<i2')
    scale = 128.0 if fmt == 'iq8' else 32768.0
    z = (raw[0::2].astype(np.float32) + 1j * raw[1::2].astype(np.float32)) / scale
    if start:
        z = z[int(start * fs):]
    if duration:
        z = z[:int(duration * fs)]
    return z.astype(np.complex64)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('path')
    ap.add_argument('--fmt', choices=('iq8', 'iq16'), help='default: from the extension')
    ap.add_argument('--fs', type=float, default=500000.0)
    ap.add_argument('--sf', type=int, default=11)
    ap.add_argument('--bw', type=float, default=250000.0)
    ap.add_argument('--sync', type=lambda v: int(v, 0), default=0x2B)
    ap.add_argument('--cr', type=int, default=1, help='1 = 4/5, 2 = 4/6, 3 = 4/7, 4 = 4/8')
    ap.add_argument('--center', type=float, default=869.525e6)
    ap.add_argument('--start', type=float, default=0.0)
    ap.add_argument('--duration', type=float, default=0.0)
    ap.add_argument('--no-crc', action='store_true')
    ap.add_argument('--ldro', type=int, default=2, choices=(0,1,2))
    ap.add_argument('--hard', action='store_true', help='hard instead of soft decoding')
    ap.add_argument('--impl-head', action='store_true')
    ap.add_argument('--pay-len', type=int, default=255)
    args = ap.parse_args()

    fmt = args.fmt or ('iq16' if args.path.lower().endswith('.iq16') else 'iq8')
    ratio = args.fs / args.bw
    if abs(ratio - round(ratio)) > 1e-6 or round(ratio) < 1:
        sys.exit(f'sample rate {args.fs:g} is not an integer multiple of bandwidth {args.bw:g}')

    samples = load(args.path, fmt, args.fs, args.start, args.duration)
    print(f'{args.path}: {len(samples)} samples ({len(samples) / args.fs:.3f} s), '
          f'os_factor {int(round(ratio))}, sync 0x{args.sync:02X}', flush=True)

    fd, tmp = tempfile.mkstemp(suffix='.c64')
    os.close(fd)
    try:
        samples.tofile(tmp)
        tb = gr.top_block('grlora_file_decode')
        src = blocks.file_source(gr.sizeof_gr_complex, tmp, False)
        # frame_sync needs os*(2^sf+2) samples; give the scheduler room for it.
        src.set_min_output_buffer(65536)
        rx = lora_sdr.lora_sdr_lora_rx(
            center_freq=int(args.center), bw=int(args.bw), cr=args.cr,
            has_crc=not args.no_crc, impl_head=args.impl_head, pay_len=args.pay_len,
            samp_rate=int(args.fs), sf=args.sf, sync_word=[args.sync],
            soft_decoding=not args.hard, ldro_mode=args.ldro, print_rx=[True, 2])
        sink = MessageSink()
        null = blocks.null_sink(gr.sizeof_char)
        tb.connect(src, rx)
        tb.connect((rx, 0), null)
        tb.msg_connect((rx, 'out'), (sink, 'in'))
        tb.run()
        print(f'frames: {len(sink.messages)}', flush=True)
        for m in sink.messages:
            print(f'  {m}', flush=True)
    finally:
        try:
            os.unlink(tmp)
        except OSError:
            pass


if __name__ == '__main__':
    main()
