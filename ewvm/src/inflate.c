/* Minimal gzip (RFC 1952) / DEFLATE (RFC 1951) decompressor.
 *
 * Used by the machine loader to unpack arm64 kernels shipped as Image.gz or
 * as EFI zboot images (MZ/zimg header wrapping a gzip payload).  The output
 * buffer is sized from the gzip trailer (ISIZE) so no dynamic growth is
 * needed; the decoder is the straightforward canonical-Huffman "puff"
 * algorithm, which is compact and easy to audit. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <ewvm/inflate.h>

#define MAXBITS 15
#define MAXSYMS 288

typedef struct {
	const uint8_t* in;
	size_t         len;
	size_t         pos;
	uint32_t       bitbuf;
	int            bitcnt;
	int            err;
} bitr_t;

typedef struct {
	short count[MAXBITS + 1];
	short symbol[MAXSYMS];
	int   nsyms;
} huff_t;

static uint32_t rd_bits(bitr_t* b, int need) {
	while(b->bitcnt < need) {
		if(b->pos >= b->len) {
			b->err = 1;
			return 0;
		}
		b->bitbuf |= (uint32_t)b->in[b->pos++] << b->bitcnt;
		b->bitcnt += 8;
	}
	uint32_t v = b->bitbuf & ((1u << need) - 1u);
	b->bitbuf >>= need;
	b->bitcnt -= need;
	return v;
}

static int huff_build(huff_t* h, const short* lengths, int n) {
	short offs[MAXBITS + 1];
	memset(h->count, 0, sizeof(h->count));
	h->nsyms = n;
	if(n > MAXSYMS)
		return -1;
	for(int s = 0; s < n; s++) {
		if(lengths[s] < 0 || lengths[s] > MAXBITS)
			return -1;
		h->count[lengths[s]]++;
	}
	int left = 1;
	for(int len = 1; len <= MAXBITS; len++) {
		left <<= 1;
		left -= h->count[len];
		if(left < 0)
			return -1; /* over-subscribed code */
	}
	offs[1] = 0;
	for(int len = 1; len < MAXBITS; len++)
		offs[len + 1] = (short)(offs[len] + h->count[len]);
	for(int s = 0; s < n; s++) {
		if(lengths[s] != 0) {
			if(offs[lengths[s]] >= n)
				return -1;
			h->symbol[offs[lengths[s]]++] = (short)s;
		}
	}
	return 0;
}

static int huff_decode(bitr_t* b, const huff_t* h) {
	int code = 0, first = 0, index = 0;
	for(int len = 1; len <= MAXBITS; len++) {
		code |= (int)rd_bits(b, 1);
		if(b->err)
			return -1;
		int count = h->count[len];
		if(code - count < first) {
			int idx = index + (code - first);
			if(idx < 0 || idx >= h->nsyms)
				return -1;
			return h->symbol[idx];
		}
		index += count;
		first += count;
		first <<= 1;
		code <<= 1;
	}
	return -1;
}

static int inflate_block(bitr_t* b, uint8_t** out_p, size_t cap,
		size_t* out_len) {
	uint8_t* out = *out_p;
	size_t op = *out_len;
	int last;
	int rc = 0;
	do {
		last = (int)rd_bits(b, 1);
		int type = (int)rd_bits(b, 2);
		if(b->err)
			return -1;
		if(type == 0) {
			/* stored block: skip to byte boundary */
			b->bitbuf = 0;
			b->bitcnt = 0;
			if(b->pos + 4 > b->len)
				return -1;
			uint16_t len = (uint16_t)(b->in[b->pos] |
					(b->in[b->pos + 1] << 8));
			uint16_t nlen = (uint16_t)(b->in[b->pos + 2] |
					(b->in[b->pos + 3] << 8));
			b->pos += 4;
			if((uint16_t)(len ^ 0xffffu) != nlen)
				return -1;
			if(b->pos + len > b->len)
				return -1;
			if(op + len > cap)
				return -1;
			memcpy(out + op, b->in + b->pos, len);
			b->pos += len;
			op += len;
			continue;
		}
		if(type != 1 && type != 2)
			return -1;

		huff_t lencode, distcode;
		short lengths[MAXSYMS + 32];
		int nlen, ndist;
		if(type == 1) {
			nlen = 288;
			ndist = 32;
			for(int s = 0; s <= 143; s++)
				lengths[s] = 8;
			for(int s = 144; s <= 255; s++)
				lengths[s] = 9;
			for(int s = 256; s <= 279; s++)
				lengths[s] = 7;
			for(int s = 280; s <= 287; s++)
				lengths[s] = 8;
			for(int s = 0; s < 32; s++)
				lengths[288 + s] = 5;
		} else {
			nlen = (int)rd_bits(b, 5) + 257;
			ndist = (int)rd_bits(b, 5) + 1;
			int ncode = (int)rd_bits(b, 4) + 4;
			if(b->err || nlen > 286 || ndist > 30)
				return -1;
			static const uint8_t order[19] = {
				16, 17, 18, 0, 8, 7, 9, 6, 10, 5,
				11, 4, 12, 3, 13, 2, 14, 1, 15
			};
			short clengths[19];
			memset(clengths, 0, sizeof(clengths));
			for(int i = 0; i < ncode; i++)
				clengths[order[i]] = (short)rd_bits(b, 3);
			if(b->err)
				return -1;
			huff_t clen;
			if(huff_build(&clen, clengths, 19) != 0)
				return -1;
			int idx = 0;
			while(idx < nlen + ndist) {
				int sym = huff_decode(b, &clen);
				if(sym < 0)
					return -1;
				if(sym < 16) {
					lengths[idx++] = (short)sym;
				} else {
					int rep, val = 0;
					if(sym == 16) {
						if(idx == 0)
							return -1;
						val = lengths[idx - 1];
						rep = 3 + (int)rd_bits(b, 2);
					} else if(sym == 17) {
						rep = 3 + (int)rd_bits(b, 3);
					} else {
						rep = 11 + (int)rd_bits(b, 7);
					}
					if(b->err || idx + rep > nlen + ndist)
						return -1;
					while(rep-- > 0)
						lengths[idx++] = (short)val;
				}
			}
		}
		if(huff_build(&lencode, lengths, nlen) != 0)
			return -1;
		if(huff_build(&distcode, lengths + nlen, ndist) != 0)
			return -1;

		static const short lbase[29] = {
			3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
			31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195,
			227, 258
		};
		static const short lext[29] = {
			0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
			2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
		};
		static const short dbase[30] = {
			1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
			193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
			6145, 8193, 12289, 16385, 24577
		};
		static const short dext[30] = {
			0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
			6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
		};
		for(;;) {
			int sym = huff_decode(b, &lencode);
			if(sym < 0)
				return -1;
			if(sym < 256) {
				if(op >= cap)
					return -1;
				out[op++] = (uint8_t)sym;
			} else if(sym == 256) {
				break;
			} else {
				sym -= 257;
				if(sym >= 29)
					return -1;
				int len = lbase[sym] + (int)rd_bits(b, lext[sym]);
				int dsym = huff_decode(b, &distcode);
				if(dsym < 0 || dsym >= 30)
					return -1;
				int dist = dbase[dsym] +
					(int)rd_bits(b, dext[dsym]);
				if(b->err)
					return -1;
				if((size_t)dist > op)
					return -1;
				if(op + (size_t)len > cap)
					return -1;
				for(int k = 0; k < len; k++) {
					out[op] = out[op - dist];
					op++;
				}
			}
		}
	} while(!last);
	*out_len = op;
	return rc;
}

int ewvm_gunzip(const uint8_t* in, size_t inlen, uint8_t** out,
		uint64_t* outlen) {
	if(out == NULL || outlen == NULL)
		return -1;
	*out = NULL;
	*outlen = 0;
	if(in == NULL || inlen < 18)
		return -1;
	if(in[0] != 0x1f || in[1] != 0x8b || in[2] != 8)
		return -1;
	uint8_t flg = in[3];
	size_t pos = 10;
	if(flg & 0x04) { /* FEXTRA */
		if(pos + 2 > inlen)
			return -1;
		size_t xl = (size_t)in[pos] | ((size_t)in[pos + 1] << 8);
		pos += 2 + xl;
	}
	if(flg & 0x08) { /* FNAME */
		while(pos < inlen && in[pos] != 0)
			pos++;
		pos++;
	}
	if(flg & 0x10) { /* FCOMMENT */
		while(pos < inlen && in[pos] != 0)
			pos++;
		pos++;
	}
	if(flg & 0x02) /* FHCRC */
		pos += 2;
	if(pos + 8 > inlen)
		return -1;
	size_t dlen = inlen - 8 - pos;
	uint32_t isize = (uint32_t)in[inlen - 4] |
		((uint32_t)in[inlen - 3] << 8) |
		((uint32_t)in[inlen - 2] << 16) |
		((uint32_t)in[inlen - 1] << 24);
	uint8_t* buf = (uint8_t*)malloc(isize > 0 ? isize : 1);
	if(buf == NULL)
		return -1;
	bitr_t b;
	memset(&b, 0, sizeof(b));
	b.in = in + pos;
	b.len = dlen;
	size_t olen = 0;
	if(inflate_block(&b, &buf, isize, &olen) != 0 || olen != isize) {
		free(buf);
		return -1;
	}
	*out = buf;
	*outlen = (uint64_t)olen;
	return 0;
}
