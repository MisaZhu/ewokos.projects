"""Weights-only Q4_K / Q6_K quantization (phase 3).

Q4_K blocks come from _vllm.quantize_q4_k (the board-verified ggml
quantizer); Q6_K blocks are hand-packed here (ggml has no q6_K
quantizer).  Checks: storage/dtype/shape, dequantize values, linear
equivalence against the dequantized fp32 reference on cpu AND kuda
(the q4k_gemv / q6k_gemv kernels), .to(float32) expansion, and that
elementwise/reduction ops reject the opaque quantized blobs.

The tiny fixture model (embd 64) cannot be quantized - the gemv kernels
need K % 256 == 0 - so these tests use standalone [N, 256] weights.
"""

import os
import struct
import unittest

import torch
from torch import functional as F

import _vllm

import helpers
from vllm.model_executor.loader import load_gguf

N, K, M = 3, 256, 2


def _pack_f32(vals):
    return struct.pack("<%df" % len(vals), *vals)


def _weights():
    # deterministic smooth values in [-1, 1]
    return [((r * K + c) % 97) / 48.0 - 1.0 for r in range(N) for c in range(K)]


def _q6_block(qs, scales, d):
    """Pack one Q6_K super-block: 256 int6 values in [-32, 31], 16 int8
    scales, f16 d.  Mirrors the ggml layout read by deq_q6_k."""
    ql = bytearray(128)
    qh = bytearray(64)
    for n in range(2):                      # two 128-element halves
        base = n * 128
        for l in range(32):
            q1 = qs[base + l] + 32
            q2 = qs[base + l + 32] + 32
            q3 = qs[base + l + 64] + 32
            q4 = qs[base + l + 96] + 32
            ql[n * 64 + l] = (q1 & 0xF) | ((q3 & 0xF) << 4)
            ql[n * 64 + l + 32] = (q2 & 0xF) | ((q4 & 0xF) << 4)
            qh[n * 32 + l] = ((q1 >> 4) & 3) | (((q2 >> 4) & 3) << 2) \
                | (((q3 >> 4) & 3) << 4) | (((q4 >> 4) & 3) << 6)
    sc = bytes(s & 0xFF for s in scales)
    return bytes(ql) + bytes(qh) + sc + struct.pack("<e", d)


def _q6_expected(qs, scales, d):
    out = []
    for n in range(2):
        for l in range(32):
            is_ = l // 16
            out.append(d * scales[is_] * qs[n * 128 + l])
            out.append(d * scales[is_ + 2] * qs[n * 128 + l + 32])
            out.append(d * scales[is_ + 4] * qs[n * 128 + l + 64])
            out.append(d * scales[is_ + 6] * qs[n * 128 + l + 96])
    # reorder: the loop above emits y[l], y[l+32], y[l+64], y[l+96]
    fixed = [0.0] * 256
    i = 0
    for n in range(2):
        for l in range(32):
            for off in (0, 32, 64, 96):
                fixed[n * 128 + l + off] = out[i]
                i += 1
    return fixed


def _q8_0_block(qs, d):
    """Pack one Q8_0 block (34 B): f16 d + 32 int8 quants."""
    return struct.pack("<e32b", d, *qs)


def _q4_0_block(qs, d):
    """Pack one Q4_0 block (18 B): f16 d + 16 nibble-pair bytes for 32
    signed values in [-8, 7] (low nibble -> 0..15, high nibble -> 16..31)."""
    packed = bytes(((qs[l] + 8) & 0xF) | (((qs[l + 16] + 8) & 0xF) << 4)
                   for l in range(16))
    return struct.pack("<e", d) + packed


def _q5_k_block(qs, scales, mins, d, dmin):
    """Pack one Q5_K super-block (176 B): f16 d + f16 dmin + 12 packed
    6-bit scale/min bytes + 32 high-bit bytes + 128 low-nibble bytes."""
    sc = bytearray(12)
    for j in range(4):
        sc[j] = (scales[j] & 63) | (((scales[j + 4] >> 4) & 3) << 6)
        sc[j + 4] = (mins[j] & 63) | (((mins[j + 4] >> 4) & 3) << 6)
        sc[j + 8] = (scales[j + 4] & 0xF) | ((mins[j + 4] & 0xF) << 4)
    qh = bytearray(32)
    ql = bytearray(128)
    for j in range(8):
        for l in range(32):
            v = qs[j * 32 + l] & 31
            if j & 1:
                ql[(j // 2) * 32 + l] |= (v & 0xF) << 4
            else:
                ql[(j // 2) * 32 + l] |= (v & 0xF)
            if v & 16:
                qh[l] |= 1 << j
    return struct.pack("<ee", d, dmin) + bytes(sc) + bytes(qh) + bytes(ql)


class TestQuantized(unittest.TestCase):

    def _x(self, device):
        return torch.tensor([[((i % 7) - 3) * 0.1 for i in range(K)]
                             for _ in range(M)], device=device)

    def _check_linear(self, wq, device):
        x = self._x(device)
        ref = F.linear(x, wq.dequantize())
        got = F.linear(x, wq)
        self.assertEqual(tuple(got.shape), (M, N))
        for a, b in zip([v for row in got.tolist() for v in row],
                        [v for row in ref.tolist() for v in row]):
            self.assertAlmostEqual(a, b, places=3)
        # bias path
        bias = torch.tensor([0.5, -0.25, 1.0], device=device)
        gb = F.linear(x, wq, bias)
        rb = F.linear(x, wq.dequantize(), bias)
        for a, b in zip([v for row in gb.tolist() for v in row],
                        [v for row in rb.tolist() for v in row]):
            self.assertAlmostEqual(a, b, places=3)

    def test_q4_k_roundtrip(self):
        vals = _weights()
        raw = _vllm.quantize_q4_k(_pack_f32(vals))
        self.assertEqual(len(raw), N * 144)
        wq = torch.frombuffer(raw, dtype=torch.q4_k).reshape(N, K)
        self.assertEqual(wq.dtype, torch.q4_k)
        self.assertEqual(tuple(wq.shape), (N, K))
        self.assertEqual(len(wq._bytes()), N * 144)
        # dequantize stays close to the fp32 source (4-bit + super-block
        # scales: allow a generous absolute band)
        deq = wq.dequantize()
        self.assertEqual(deq.dtype, torch.float32)
        for a, b in zip(deq.reshape(-1).tolist(), vals):
            self.assertLess(abs(a - b), 0.1)
        # .to(float32) is the same expansion
        for a, b in zip(wq.to(torch.float32).reshape(-1).tolist(),
                        deq.reshape(-1).tolist()):
            self.assertEqual(a, b)
        for device in ("cpu", "kuda"):
            self._check_linear(wq.to(device), device)

    def test_q6_k_known_values(self):
        qs = [(i % 64) - 32 for i in range(256)]
        scales = [1, 2, -1, 3, 2, -2, 1, 4] * 2
        d = 0.5
        raw = _q6_block(qs, scales, d) * N
        wq = torch.frombuffer(raw, dtype=torch.q6_k).reshape(N, K)
        self.assertEqual(wq.dtype, torch.q6_k)
        self.assertEqual(len(wq._bytes()), N * 210)
        want = _q6_expected(qs, scales, d)
        got = wq.dequantize().reshape(-1).tolist()
        for r in range(N):
            for a, b in zip(got[r * K:(r + 1) * K], want):
                self.assertAlmostEqual(a, b, places=6)
        for device in ("cpu", "kuda"):
            self._check_linear(wq.to(device), device)

    def test_q8_0_q4_0_q5_k_known_values(self):
        # Q8_0: K=64 (2 blocks of 32 weights per row)
        qs8 = [((i * 5) % 31) - 15 for i in range(32)]
        raw8 = _q8_0_block(qs8, 0.25) * (N * 2)
        wq8 = torch.frombuffer(raw8, dtype=torch.q8_0).reshape(N, 64)
        self.assertEqual(wq8.dtype, torch.q8_0)
        self.assertEqual(len(wq8._bytes()), N * 2 * 34)
        deq8 = wq8.dequantize().reshape(-1).tolist()
        for i in range(32):
            self.assertAlmostEqual(deq8[i], 0.25 * qs8[i], places=6)

        # Q4_0: K=64 (2 blocks of 32 weights per row)
        qs4 = [((i * 3) % 16) - 8 for i in range(32)]
        raw4 = _q4_0_block(qs4, 0.5) * (N * 2)
        wq4 = torch.frombuffer(raw4, dtype=torch.q4_0).reshape(N, 64)
        self.assertEqual(wq4.dtype, torch.q4_0)
        self.assertEqual(len(wq4._bytes()), N * 2 * 18)
        deq4 = wq4.dequantize().reshape(-1).tolist()
        for i in range(32):
            self.assertAlmostEqual(deq4[i], 0.5 * qs4[i], places=6)

        # Q5_K: K=256 (1 super-block of 256 weights per row)
        qs5 = [(i * 7) % 32 for i in range(256)]
        sc5 = [1, 3, 2, 5, 17, 9, 4, 21]
        mn5 = [0, 2, 1, 3, 6, 4, 18, 7]
        raw5 = _q5_k_block(qs5, sc5, mn5, 0.25, 0.125) * N
        wq5 = torch.frombuffer(raw5, dtype=torch.q5_k).reshape(N, K)
        self.assertEqual(wq5.dtype, torch.q5_k)
        self.assertEqual(len(wq5._bytes()), N * 176)
        deq5 = wq5.dequantize().reshape(-1).tolist()
        for j in range(8):
            for l in range(32):
                want = 0.25 * sc5[j] * qs5[j * 32 + l] - 0.125 * mn5[j]
                self.assertAlmostEqual(deq5[j * 32 + l], want, places=6)

        x64 = torch.tensor([[((i % 7) - 3) * 0.1 for i in range(64)]
                            for _ in range(M)])
        for device in ("cpu", "kuda"):
            self._check_linear(wq5.to(device), device)
            xd = x64.to(device)
            for wq in (wq8.to(device), wq4.to(device)):
                ref = F.linear(xd, wq.dequantize())
                got = F.linear(xd, wq)
                for a, b in zip(got.reshape(-1).tolist(),
                                ref.reshape(-1).tolist()):
                    self.assertAlmostEqual(a, b, places=3)

    def test_quant_rejects_elementwise(self):
        raw = _vllm.quantize_q4_k(_pack_f32(_weights()))
        wq = torch.frombuffer(raw, dtype=torch.q4_k).reshape(N, K)
        with self.assertRaises(RuntimeError):
            torch.add(wq, wq)
        with self.assertRaises(RuntimeError):
            wq.sum()
        with self.assertRaises(RuntimeError):
            wq.tolist()
        with self.assertRaises(RuntimeError):
            wq.item()
        with self.assertRaises(ValueError):
            _vllm.quantize_q4_k(_pack_f32([0.0] * 255))

    def test_frombuffer_block_accounting(self):
        # 2 blocks + 100 trailing bytes -> exactly 512 elements
        raw = _vllm.quantize_q4_k(_pack_f32(_weights()[:512])) + b"\x00" * 100
        t = torch.frombuffer(raw, dtype=torch.q4_k)
        self.assertEqual(tuple(t.shape), (512,))


def _gstr(s):
    b = s.encode("utf-8")
    return struct.pack("<Q", len(b)) + b


def _kv(key, typ, payload):
    return _gstr(key) + struct.pack("<I", typ) + payload


def _write_quant_gguf(path):
    """Minimal llama GGUF (embd 256) whose attn_q is Q4_K and ffn_gate is
    Q6_K - both K % 256 == 0, so load_gguf must keep them as raw blocks.
    token_embd stays F32 (and its K is not 256-divisible anyway)."""
    vals = _weights()                       # 3 x 256 fp32 source
    q4 = _vllm.quantize_q4_k(_pack_f32(vals))
    q5 = _q5_k_block([(i * 3) % 32 for i in range(256)],
                     [2] * 8, [1] * 8, 0.25, 0.125) * N
    q6 = _q6_block([(i % 64) - 32 for i in range(256)], [1] * 16, 0.5) * N
    q8 = _q8_0_block([(i % 15) - 7 for i in range(32)], 0.25) * (N * 8)
    q40 = _q4_0_block([(i % 16) - 8 for i in range(32)], 0.5) * (N * 8)
    emb = _pack_f32([0.01] * (4 * 256))     # vocab 4, embd 256
    kvs = [
        _kv("general.architecture", 8, _gstr("llama")),
        _kv("llama.block_count", 4, struct.pack("<I", 1)),
        _kv("llama.embedding_length", 4, struct.pack("<I", 256)),
        _kv("llama.attention.head_count", 4, struct.pack("<I", 4)),
        _kv("llama.feed_forward_length", 4, struct.pack("<I", 256)),
        _kv("llama.context_length", 4, struct.pack("<I", 32)),
    ]
    kv = b"".join(kvs)
    tensors = [
        ("token_embd.weight", (256, 4), 0, emb),
        ("blk.0.attn_q.weight", (256, 3), 12, q4),
        ("blk.0.attn_k.weight", (256, 3), 8, q8),
        ("blk.0.attn_v.weight", (256, 3), 2, q40),
        ("blk.0.ffn_up.weight", (256, 3), 13, q5),
        ("blk.0.ffn_gate.weight", (256, 3), 14, q6),
    ]
    header = struct.pack("<IIQQ", 0x46554747, 3, len(tensors), len(kvs)) + kv
    directory = b""
    offset = 0
    for name, dims, typ, raw in tensors:
        directory += _gstr(name)
        directory += struct.pack("<I", len(dims))
        directory += struct.pack("<%dQ" % len(dims), *dims)
        directory += struct.pack("<I", typ)
        directory += struct.pack("<Q", offset)
        offset += (len(raw) + 31) & ~31
    pos = len(header) + len(directory)
    data_offset = (pos + 31) & ~31
    with open(path, "wb") as f:
        f.write(header)
        f.write(directory)
        f.write(b"\x00" * (data_offset - pos))
        for _, _, _, raw in tensors:
            f.write(raw)
            f.write(b"\x00" * (((len(raw) + 31) & ~31) - len(raw)))
    return vals


class TestQuantizedLoader(unittest.TestCase):

    def test_gguf_keeps_quantized_projections(self):
        path = os.path.join(helpers.FIXTURES, "gguf", "quant-probe.gguf")
        vals = _write_quant_gguf(path)
        try:
            cfg, weights = load_gguf(path)
            self.assertEqual(cfg.n_embd, 256)
            wq = weights["layers.0.self_attn.q_proj.weight"]
            self.assertEqual(wq.dtype, torch.q4_k)
            self.assertEqual(tuple(wq.shape), (3, 256))
            for a, b in zip(wq.dequantize().reshape(-1).tolist(), vals):
                self.assertLess(abs(a - b), 0.1)
            wg = weights["layers.0.mlp.gate_proj.weight"]
            self.assertEqual(wg.dtype, torch.q6_k)
            self.assertEqual(tuple(wg.shape), (3, 256))
            self.assertEqual(weights["layers.0.self_attn.k_proj.weight"].dtype,
                             torch.q8_0)
            self.assertEqual(weights["layers.0.self_attn.v_proj.weight"].dtype,
                             torch.q4_0)
            self.assertEqual(weights["layers.0.mlp.up_proj.weight"].dtype,
                             torch.q5_k)
            # non-projection tensors expand to fp32
            self.assertEqual(weights["embed_tokens.weight"].dtype,
                             torch.float32)
            # the kept blocks run through linear on both devices
            for device in ("cpu", "kuda"):
                x = torch.tensor([[0.1] * 256], device=device)
                got = F.linear(x, wq.to(device))
                ref = F.linear(x, wq.to(device).dequantize())
                for a, b in zip(got.reshape(-1).tolist(),
                                ref.reshape(-1).tolist()):
                    self.assertAlmostEqual(a, b, places=3)
        finally:
            os.remove(path)


class TestFusedAttendDecode(unittest.TestCase):

    @staticmethod
    def _ref_attend_decode(q, k, v, n_head_kv, group, scale, softcap=0.0):
        outs = []
        for kvh in range(n_head_kv):
            kh = k.select(1, kvh)
            vh = v.select(1, kvh)
            for g in range(group):
                qh = q.select(0, 0).select(0, kvh * group + g)
                scores = torch.matmul(kh, qh) * scale
                if softcap > 0:
                    scores = torch.tanh(scores * (1.0 / softcap)) * softcap
                probs = torch.softmax(scores.reshape(1, scores.shape[0]), -1)
                outs.append(torch.matmul(probs, vh))
        return torch.cat(outs, 1)

    def test_attend_decode_matches_reference_cpu_and_kuda(self):
        from vllm.model_executor.layers import attend_decode
        torch.manual_seed(123)
        H, KVH, D, S = 8, 2, 64, 33
        q = torch.randn(1, H, D)
        k = torch.randn(S, KVH, D)
        v = torch.randn(S, KVH, D)
        scale = D ** -0.5
        for softcap in (0.0, 2.5):
            ref = self._ref_attend_decode(q, k, v, KVH, H // KVH,
                                          scale, softcap)
            for dev in ("cpu", "kuda"):
                got = attend_decode(q.to(dev), k.to(dev), v.to(dev),
                                    KVH, H // KVH, scale, softcap)
                self.assertEqual(tuple(got.shape), (1, H * D))
                for a, b in zip(got.reshape(-1).tolist(),
                                ref.reshape(-1).tolist()):
                    self.assertAlmostEqual(a, b, delta=1e-4)


if __name__ == "__main__":
    unittest.main()