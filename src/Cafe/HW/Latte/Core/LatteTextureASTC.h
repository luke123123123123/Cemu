#pragma once
// Transcoding of BC1 blocks to ASTC 4x4 blocks (LDR, 128 bit per block).
// Used on GPUs that have no BC support but have ASTC (e.g. Mali). Uses 4x less memory than decoding to RGBA8.
// 4-color BC1 blocks are converted (almost) losslessly. 3-color blocks are approximated.
// Blocks with 1-bit transparency become a flat color with an exact alpha mask.

namespace LatteTextureASTC
{
	struct Block128
	{
		uint64 lo;
		uint64 hi;
	};

	static inline void PutBits(Block128& b, sint32 pos, uint64 v, sint32 n)
	{
		if (pos >= 64)
			b.hi |= v << (pos - 64);
		else
		{
			b.lo |= v << pos;
			if (pos + n > 64)
				b.hi |= v >> (64 - pos);
		}
	}

	static inline uint32 Reverse32(uint32 x)
	{
		x = ((x >> 1) & 0x55555555u) | ((x & 0x55555555u) << 1);
		x = ((x >> 2) & 0x33333333u) | ((x & 0x33333333u) << 2);
		x = ((x >> 4) & 0x0F0F0F0Fu) | ((x & 0x0F0F0F0Fu) << 4);
		x = ((x >> 8) & 0x00FF00FFu) | ((x & 0x00FF00FFu) << 8);
		return (x >> 16) | (x << 16);
	}

	// block mode 66 = 4x4 weight grid, 2 bit weights, single plane. CEM 8 = RGB direct, CEM 12 = RGBA direct. All endpoint values use 8 bits
	static inline void Pack(uint8* out, uint32 cem, const uint8* endpointValues, sint32 numValues, uint32 weights2bit /* 16 weights, 2 bit each */)
	{
		Block128 b{ 66ull | ((uint64)cem << 13), 0 };
		for (sint32 i = 0; i < numValues; i++)
			PutBits(b, 17 + i * 8, endpointValues[i], 8);
		b.hi |= (uint64)Reverse32(weights2bit) << 32;
		memcpy(out, &b.lo, 8); // little endian host assumed (ARM64 / x64)
		memcpy(out + 8, &b.hi, 8);
	}

	static inline void FinishOpaque(uint8* out, const sint32 e0[3], const sint32 e1[3], uint32 weights)
	{
		// the decoder swaps the endpoints when sum(e1) < sum(e0) (blue contraction mode), so keep e1 >= e0 and invert the weights if needed
		const sint32* a = e0;
		const sint32* b = e1;
		if ((e1[0] + e1[1] + e1[2]) < (e0[0] + e0[1] + e0[2]))
		{
			a = e1;
			b = e0;
			weights = ~weights; // 3 - w for 2 bit values
		}
		uint8 v[6] = { (uint8)a[0], (uint8)b[0], (uint8)a[1], (uint8)b[1], (uint8)a[2], (uint8)b[2] };
		Pack(out, 8, v, 6, weights);
	}

	static inline void Expand565(uint16 c, sint32 rgb[3])
	{
		sint32 r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
		rgb[0] = (r << 3) | (r >> 2);
		rgb[1] = (g << 2) | (g >> 4);
		rgb[2] = (b << 3) | (b >> 2);
	}

	// returns 1 if the block contains transparent texels
	static inline sint32 BC1BlockToASTC4x4(const uint8* bc1, uint8* astcOut)
	{
		uint16 c0, c1;
		uint32 idx;
		memcpy(&c0, bc1, 2);
		memcpy(&c1, bc1 + 2, 2);
		memcpy(&idx, bc1 + 4, 4);
		sint32 e0[3], e1[3];
		Expand565(c0, e0);
		Expand565(c1, e1);

		if (c0 > c1)
		{
			// 4 color mode. BC1 index -> ASTC weight: 0->0, 1->3, 2->1, 3->2
			// (idx 0 = e0, idx 2 = 2/3 e0 + 1/3 e1, idx 3 = 1/3 e0 + 2/3 e1, idx 1 = e1)
			uint32 w = 0;
			for (sint32 i = 0; i < 16; i++)
			{
				static const uint32 map[4] = { 0, 3, 1, 2 };
				w |= map[(idx >> (i * 2)) & 3] << (i * 2);
			}
			FinishOpaque(astcOut, e0, e1, w);
			return 0;
		}

		// 3 color mode (index 3 = transparent black)
		bool hasTransparent = false;
		for (sint32 i = 0; i < 16; i++)
			if (((idx >> (i * 2)) & 3) == 3)
				hasTransparent = true;

		if (hasTransparent)
		{
			// flat color (average of the opaque texels) + exact alpha mask
			sint32 mid[3] = { (e0[0] + e1[0]) / 2, (e0[1] + e1[1]) / 2, (e0[2] + e1[2]) / 2 };
			sint32 sum[3] = { 0, 0, 0 };
			sint32 count = 0;
			uint32 w = 0;
			for (sint32 i = 0; i < 16; i++)
			{
				uint32 ix = (idx >> (i * 2)) & 3;
				if (ix == 3)
				{
					w |= 3u << (i * 2);
					continue;
				}
				const sint32* c = (ix == 0) ? e0 : ((ix == 1) ? e1 : mid);
				sum[0] += c[0];
				sum[1] += c[1];
				sum[2] += c[2];
				count++;
			}
			sint32 avg[3] = { 0, 0, 0 };
			if (count > 0)
			{
				avg[0] = sum[0] / count;
				avg[1] = sum[1] / count;
				avg[2] = sum[2] / count;
			}
			uint8 v[8] = { (uint8)avg[0], (uint8)avg[0], (uint8)avg[1], (uint8)avg[1], (uint8)avg[2], (uint8)avg[2], 255, 0 };
			Pack(astcOut, 12, v, 8, w);
			return 1;
		}

		// opaque 3 color mode: palette is e0, e1 and (e0+e1)/2
		if (c0 == c1)
		{
			FinishOpaque(astcOut, e0, e1, 0);
			return 0;
		}
		// Stretch the endpoints so that the weight steps (0, 1/3, 2/3, 1) hit e0, the middle and e1:
		// P = e0, Q = e0 + 1.5238 * (e1 - e0). Weights: e0 -> 0, middle -> 1, e1 -> 2
		sint32 q[3];
		bool qValid = true;
		for (sint32 k = 0; k < 3; k++)
		{
			sint32 d = e1[k] - e0[k];
			q[k] = e0[k] + (d * 1561 + (d >= 0 ? 512 : -512)) / 1024;
			if (q[k] < 0 || q[k] > 255)
				qValid = false;
		}
		uint32 w = 0;
		if (qValid)
		{
			for (sint32 i = 0; i < 16; i++)
			{
				static const uint32 map[4] = { 0, 2, 1, 0 };
				w |= map[(idx >> (i * 2)) & 3] << (i * 2);
			}
			FinishOpaque(astcOut, e0, q, w);
		}
		else
		{
			// fallback: middle color is approximated by the nearest weight step
			for (sint32 i = 0; i < 16; i++)
			{
				static const uint32 map[4] = { 0, 3, 1, 0 };
				w |= map[(idx >> (i * 2)) & 3] << (i * 2);
			}
			FinishOpaque(astcOut, e0, e1, w);
		}
		return 0;
	}
}
