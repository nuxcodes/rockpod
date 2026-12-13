/*
 * ALAC (Apple Lossless Audio Codec) decoder
 * Copyright (c) 2005 David Hammerton
 * All rights reserved.
 *
 * This is the actual decoder.
 *
 * http://crazney.net/programs/itunes/alac.html
 * 
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use,
 * copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
 * OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include "codeclib.h"
#include "decomp.h"

static int16_t predictor_coef_table[ALAC_MAX_CHANNELS][32] IBSS_ATTR;


/* Endian/aligment safe functions - only used in alac_set_info() */
static uint32_t get_uint32be(unsigned char* p)
{
  return((p[0]<<24) | (p[1]<<16) | (p[2]<<8) | p[3]);
}

static uint16_t get_uint16be(unsigned char* p)
{
  return((p[0]<<8) | p[1]);
}

bool alac_set_info(alac_file *alac, char *inputbuffer)
{
  unsigned char* ptr = (unsigned char*)inputbuffer;
  ptr += 4; /* size */
  ptr += 4; /* frma */
  ptr += 4; /* alac */
  ptr += 4; /* size */
  ptr += 4; /* alac */

  ptr += 4; /* 0 ? */

  alac->setinfo_max_samples_per_frame = get_uint32be(ptr); /* buffer size / 2 ? */
  ptr += 4;
  alac->setinfo_7a = *ptr++;
  alac->setinfo_sample_size = *ptr++;
  alac->setinfo_rice_historymult = *ptr++;
  alac->setinfo_rice_initialhistory = *ptr++;
  alac->setinfo_rice_kmodifier = *ptr++;
  alac->setinfo_7f = *ptr++;

  alac->setinfo_80 = get_uint16be(ptr);
  ptr += 2;
  alac->setinfo_82 = get_uint32be(ptr);
  ptr += 4;
  alac->setinfo_86 = get_uint32be(ptr);
  ptr += 4;
  alac->setinfo_8a_rate = get_uint32be(ptr);
  ptr += 4;

  /* setinfo_7f is the number of channels. The decoder and its buffers can't
     handle anything outside of these limits. */
  return alac->setinfo_7f <= ALAC_MAX_CHANNELS &&
         alac->setinfo_max_samples_per_frame > 0 &&
         alac->setinfo_max_samples_per_frame <= ALAC_BLOCKSIZE &&
         alac->setinfo_sample_size >= 16 && alac->setinfo_sample_size <= 32 &&
         alac->setinfo_rice_kmodifier >= 1 &&
         alac->setinfo_rice_kmodifier <= 16;
}

/* stream reading */

/* supports reading 1 to 16 bits, in big endian format */
static inline uint32_t readbits_16(alac_file *alac, int bits)
{
    uint32_t result;
    int new_accumulator;

    result = (alac->input_buffer[0] << 16) |
             (alac->input_buffer[1] << 8) |
             (alac->input_buffer[2]);

    /* shift left by the number of bits we've already read,
     * so that the top 'n' bits of the 24 bits we read will
     * be the return bits */
    result = result << alac->input_buffer_bitaccumulator;

    result = result & 0x00ffffff;

    /* and then only want the top 'n' bits from that, where
     * n is 'bits' */
    result = result >> (24 - bits);

    new_accumulator = (alac->input_buffer_bitaccumulator + bits);

    /* increase the buffer pointer if we've read over n bytes. */
    alac->input_buffer += (new_accumulator >> 3);

    /* and the remainder goes back into the bit accumulator */
    alac->input_buffer_bitaccumulator = (new_accumulator & 7);

    return result;
}

/* supports reading 1 to 32 bits, in big endian format */
static inline uint32_t readbits(alac_file *alac, int bits)
{
    int32_t result = 0;

    if (bits > 16)
    {
        bits -= 16;
        result = readbits_16(alac, 16) << bits;
    }

    result |= readbits_16(alac, bits);

    return result;
}

/* true if more bits were read than the frame contains */
static inline bool input_overrun(alac_file *alac)
{
    return alac->input_buffer + (alac->input_buffer_bitaccumulator > 0)
           > alac->input_end;
}

static inline void skipbits(alac_file *alac, uint32_t bits)
{
    bits += alac->input_buffer_bitaccumulator;
    alac->input_buffer += bits >> 3;
    alac->input_buffer_bitaccumulator = bits & 7;
}

#define count_leading_zeros(x) bs_generic(x, BS_CLZ|BS_SHORT)

#define RICE_THRESHOLD 8 // maximum number of bits for a rice prefix.

/* Left aligned bit cache, holds at least 25 bits after a refill */
struct bitcache
{
    const unsigned char *ptr;
    uint32_t bits;
    int count;
};

static FORCE_INLINE void bitcache_refill(struct bitcache *bc)
{
    while (bc->count <= 24)
    {
        bc->bits |= (uint32_t)*bc->ptr++ << (24 - bc->count);
        bc->count += 8;
    }
}

static FORCE_INLINE void bitcache_drop(struct bitcache *bc, int n)
{
    bc->bits <<= n;
    bc->count -= n;
}

static FORCE_INLINE uint32_t entropy_decode_value(struct bitcache *bc,
                                                  int readsamplesize,
                                                  int k)
{
    uint32_t x = 0; // decoded value

    bitcache_refill(bc);

    // read x, number of 1s before 0 represent the rice value.
#if !defined(CPU_ARM) || ARM_ARCH >= 5
    x = __builtin_clz(~bc->bits | 1);
    if (x > RICE_THRESHOLD)
        x = RICE_THRESHOLD + 1;
    bitcache_drop(bc, x);
#else
    while (x <= RICE_THRESHOLD && (int32_t)bc->bits < 0)
    {
        bitcache_drop(bc, 1);
        x++;
    }
#endif

    if (x > RICE_THRESHOLD)
    {
        // read the number from the bit stream (raw value)
        x = 0;
        bitcache_refill(bc);
        if (readsamplesize > 16)
        {
            readsamplesize -= 16;
            x = (bc->bits >> 16) << readsamplesize;
            bitcache_drop(bc, 16);
            bitcache_refill(bc);
        }
        x |= bc->bits >> (32 - readsamplesize);
        bitcache_drop(bc, readsamplesize);
    }
    else
    {
        bitcache_drop(bc, 1); // the terminating 0

        if (k != 1)
        {
            uint32_t extrabits = bc->bits >> (32 - k);

            // x = x * (2^k - 1)
            x = (x << k) - x;

            if (extrabits > 1)
            {
                x += extrabits - 1;
                bitcache_drop(bc, k);
            }
            else
                bitcache_drop(bc, k - 1);
        }
    }

    return x;
}

static bool entropy_rice_decode(alac_file* alac,
                         int32_t* output_buffer,
                         int output_size,
                         int readsamplesize,
                         int rice_historymult) ICODE_ATTR_ALAC;
static bool entropy_rice_decode(alac_file* alac,
                         int32_t* output_buffer,
                         int output_size,
                         int readsamplesize,
                         int rice_historymult)
{
    const int          rice_kmodifier = alac->setinfo_rice_kmodifier;
    const unsigned int rice_kmodifier_mask = (1 << rice_kmodifier) - 1;
    const unsigned char * const input_end = alac->input_end;
    int                output_count;
    uint32_t           history = alac->setinfo_rice_initialhistory;
    uint32_t           sign_modifier = 0;
    struct bitcache    bc = { alac->input_buffer, 0, 0 };

    bitcache_refill(&bc);
    bitcache_drop(&bc, alac->input_buffer_bitaccumulator);

    for (output_count = 0; output_count < output_size; output_count++)
    {
        uint32_t       decoded_value;
        int            k;

        /* The cache holds up to 4 bytes that were not consumed yet */
        if (UNLIKELY(bc.ptr > input_end + 4))
            return false;

        k = 31 - rice_kmodifier - count_leading_zeros((history >> 9) + 3);

        if (k < 0) k += rice_kmodifier;
        else k = rice_kmodifier;

        decoded_value = entropy_decode_value(&bc, readsamplesize, k);
        decoded_value += sign_modifier;

        // the sign is stored in the low bit
        output_buffer[output_count] =
            (int32_t)(decoded_value >> 1) ^ -(int32_t)(decoded_value & 1);

        sign_modifier = 0;

        // update history
        if (decoded_value > 0xFFFF)
            history = 0xFFFF;
        else
            history += (decoded_value * rice_historymult)
                     - ((history * rice_historymult) >> 9);

        // special case, for compressed blocks of 0
        if ((history < 128) && (output_count + 1 < output_size))
        {
            int        block_size;

            sign_modifier = 1;

            k = count_leading_zeros(history) + ((history + 16) / 64) - 24;

            // note: block_size is always 16bit
            block_size = entropy_decode_value(&bc, 16, k) & rice_kmodifier_mask;

            // got block_size 0s
            if (block_size > 0)
            {
                if (block_size >= output_size - output_count)
                    return false;

                memset(&output_buffer[output_count + 1], 0,
                       block_size * sizeof(*output_buffer));
                output_count += block_size;
            }

            history = 0;
        }
    }

    /* Hand the position back, without the bits that are still cached */
    bc.ptr -= (bc.count + 7) >> 3;
    alac->input_buffer = (unsigned char *)bc.ptr;
    alac->input_buffer_bitaccumulator = -bc.count & 7;

    return !input_overrun(alac);
}

#define SIGN_EXTENDED32(val, bits) \
    ((int32_t)((uint32_t)(val) << (32 - (bits))) >> (32 - (bits)))

/* Adaptive FIR filter, always inlined so that a constant order is unrolled */
static FORCE_INLINE void fir_adapt(const int32_t *error_buffer,
                                   int32_t *buffer_out,
                                   int output_size,
                                   int readsamplesize,
                                   int16_t *coefs,
                                   const int order,
                                   int quantitization)
{
    const int rounding = quantitization ? 1 << (quantitization - 1) : 0;
    const int shift = 32 - readsamplesize;
    int i, j;

    for (i = order + 1; i < output_size; i++)
    {
        const int32_t first = buffer_out[0];
        int error_val = error_buffer[i];
        int sum = rounding;

#pragma GCC unroll 8
        for (j = 1; j <= order; j++)
            sum += (buffer_out[j] - first) * coefs[order - j];

        sum = (sum >> quantitization) + first + error_val;
        buffer_out[order + 1] = (int32_t)((uint32_t)sum << shift) >> shift;

        if (error_val > 0)
        {
#pragma GCC unroll 8
            for (j = 1; j <= order; j++)
            {
                int val = first - buffer_out[j];

                if (val < 0)
                {
                    coefs[order - j]++;
                    val = -val;
                }
                else if (val > 0)
                    coefs[order - j]--;

                error_val -= (val >> quantitization) * j;
                if (error_val <= 0)
                    break;
            }
        }
        else if (error_val < 0)
        {
#pragma GCC unroll 8
            for (j = 1; j <= order; j++)
            {
                int val = first - buffer_out[j];

                if (val > 0)
                {
                    coefs[order - j]++;
                    val = -val;
                }
                else if (val < 0)
                    coefs[order - j]--;

                error_val -= (val >> quantitization) * j;
                if (error_val >= 0)
                    break;
            }
        }

        buffer_out++;
    }
}

static void predictor_decompress_fir_adapt(int32_t *error_buffer,
                                           int32_t *buffer_out,
                                           int output_size,
                                           int readsamplesize,
                                           int16_t *predictor_coef_table,
                                           int predictor_coef_num,
                                           int predictor_quantitization) ICODE_ATTR_ALAC;
static void predictor_decompress_fir_adapt(int32_t *error_buffer,
                                           int32_t *buffer_out,
                                           int output_size,
                                           int readsamplesize,
                                           int16_t *predictor_coef_table,
                                           int predictor_coef_num,
                                           int predictor_quantitization)
{
    int i;

    /* first sample always copies */
    *buffer_out = *error_buffer;

    if (!predictor_coef_num)
    {
        if (output_size <= 1) return;
        memmove(buffer_out+1, error_buffer+1, (output_size-1) * 4);
        return;
    }

    if (predictor_coef_num == 0x1f) /* 11111 - max value of predictor_coef_num */
    { /* second-best case scenario for fir decompression,
       * error describes a small difference from the previous sample only
       */
        if (output_size <= 1) return;
        for (i = 0; i < output_size - 1; i++)
        {
            int32_t prev_value;
            int32_t error_value;

            prev_value = buffer_out[i];
            error_value = error_buffer[i+1];
            buffer_out[i+1] = SIGN_EXTENDED32((prev_value + error_value), readsamplesize);
        }
        return;
    }

    /* read warm-up samples */
    if (predictor_coef_num > 0)
    {
        int i;
        for (i = 0; i < predictor_coef_num; i++)
        {
            int32_t val;

            val = buffer_out[i] + error_buffer[i+1];

            val = SIGN_EXTENDED32(val, readsamplesize);

            buffer_out[i+1] = val;
        }
    }

    /* Constant orders are much faster. The encoder of ffmpeg uses 4 to 6 and
     * the one of Apple 4 and 8. */
#define FIR_ADAPT(order) \
    fir_adapt(error_buffer, buffer_out, output_size, readsamplesize, \
              predictor_coef_table, (order), predictor_quantitization)

    switch (predictor_coef_num)
    {
    case 4:
        FIR_ADAPT(4);
        break;
    case 5:
        FIR_ADAPT(5);
        break;
    case 6:
        FIR_ADAPT(6);
        break;
    case 8:
        FIR_ADAPT(8);
        break;
    default:
        FIR_ADAPT(predictor_coef_num);
        break;
    }
#undef FIR_ADAPT
}

/* Undo the mid/side style mixing of the two channels */
static void decorrelate_stereo(int32_t *buffer0,
                               int32_t *buffer1,
                               int numsamples,
                               int interlacing_shift,
                               int interlacing_leftweight,
                               int scale) ICODE_ATTR_ALAC;
static void decorrelate_stereo(int32_t *buffer0,
                               int32_t *buffer1,
                               int numsamples,
                               int interlacing_shift,
                               int interlacing_leftweight,
                               int scale)
{
    int i;

    for (i = 0; i < numsamples; i++)
    {
        int32_t difference = buffer1[i];
        int32_t right = buffer0[i] -
            ((difference * interlacing_leftweight) >> interlacing_shift);

        buffer0[i] = (right + difference) << scale;
        buffer1[i] = right << scale;
    }
}

static void scale_samples(int32_t *buffer, int numsamples, int scale)
    ICODE_ATTR_ALAC;
static void scale_samples(int32_t *buffer, int numsamples, int scale)
{
    int i;

    for (i = 0; i < numsamples; i++)
        buffer[i] = buffer[i] << scale;
}

/* Append the uncompressed low byte to every sample, common for 24 bit */
static void append_low_bytes(int32_t *buffer0,
                             int32_t *buffer1,
                             int numsamples,
                             const unsigned char *ptr,
                             int bitpos,
                             int scale) ICODE_ATTR_ALAC;
static void append_low_bytes(int32_t *buffer0,
                             int32_t *buffer1,
                             int numsamples,
                             const unsigned char *ptr,
                             int bitpos,
                             int scale)
{
    const int shift = 8 - bitpos;
    uint32_t bits = *ptr++;
    int i;

    for (i = 0; i < numsamples; i++)
    {
        bits = (bits << 8) | *ptr++;
        buffer0[i] = ((buffer0[i] << 8) | ((bits >> shift) & 0xff)) << scale;
        bits = (bits << 8) | *ptr++;
        buffer1[i] = ((buffer1[i] << 8) | ((bits >> shift) & 0xff)) << scale;
    }
}

/* Returns the number of samples or a negative value on error */
static int decode_frame(alac_file *alac,
                        int32_t outputbuffer[ALAC_MAX_CHANNELS][ALAC_BLOCKSIZE],
                        int channels,
                        void (*yield)(void)) ICODE_ATTR_ALAC;
static int decode_frame(alac_file *alac,
                        int32_t outputbuffer[ALAC_MAX_CHANNELS][ALAC_BLOCKSIZE],
                        int channels,
                        void (*yield)(void))
{
    const int infosamplesize = alac->setinfo_sample_size;
    uint32_t outputsamples = alac->setinfo_max_samples_per_frame;
    int interlacing_shift = 0;
    int interlacing_leftweight = 0;
    int uncompressed_bits;
    int hassize;
    int isnotcompressed;
    int ch, i;
    alac_file lowbits = *alac; /* reads the uncompressed low bits */

    /* element instance tag and unused header bits */
    readbits(alac, 4);
    readbits(alac, 12);

    hassize = readbits(alac, 1); /* the output sample size is stored soon */

    /* number of low bytes of each sample that are not compressed */
    uncompressed_bits = readbits(alac, 2) * 8;

    isnotcompressed = readbits(alac, 1); /* whether the frame is compressed */

    if (hassize)
        outputsamples = readbits(alac, 32);

    if (outputsamples == 0 || outputsamples > ALAC_BLOCKSIZE)
        return ALAC_ERR_DATA;

    yield();

    if (!isnotcompressed)
    {
        const int readsamplesize =
            infosamplesize - uncompressed_bits + channels - 1;
        int prediction_type[ALAC_MAX_CHANNELS];
        int prediction_quantitization[ALAC_MAX_CHANNELS];
        int ricemodifier[ALAC_MAX_CHANNELS];
        int predictor_coef_num[ALAC_MAX_CHANNELS];

        if (readsamplesize < 1 || readsamplesize > 32)
            return ALAC_ERR_DATA;

        interlacing_shift = readbits(alac, 8);
        interlacing_leftweight = readbits(alac, 8);
        if (interlacing_shift > 31)
            return ALAC_ERR_DATA;

        for (ch = 0; ch < channels; ch++)
        {
            prediction_type[ch] = readbits(alac, 4);
            prediction_quantitization[ch] = readbits(alac, 4);
            ricemodifier[ch] = readbits(alac, 3);
            predictor_coef_num[ch] = readbits(alac, 5);

            for (i = 0; i < predictor_coef_num[ch]; i++)
                predictor_coef_table[ch][i] = (int16_t)readbits(alac, 16);
        }

        if (uncompressed_bits)
        {
            lowbits = *alac;
            skipbits(alac, outputsamples * channels * uncompressed_bits);
        }

        if (input_overrun(alac))
            return ALAC_ERR_DATA;

        for (ch = 0; ch < channels; ch++)
        {
            yield();

            if (!entropy_rice_decode(alac, outputbuffer[ch], outputsamples,
                    readsamplesize,
                    ricemodifier[ch] * alac->setinfo_rice_historymult / 4))
                return ALAC_ERR_DATA;

            yield();

            /* Any other type runs a first order pass before the normal one */
            if (prediction_type[ch] != 0)
                predictor_decompress_fir_adapt(outputbuffer[ch],
                                               outputbuffer[ch],
                                               outputsamples,
                                               readsamplesize,
                                               NULL, 31, 0);

            predictor_decompress_fir_adapt(outputbuffer[ch],
                                           outputbuffer[ch],
                                           outputsamples,
                                           readsamplesize,
                                           predictor_coef_table[ch],
                                           predictor_coef_num[ch],
                                           prediction_quantitization[ch]);
        }
    }
    else
    {
        uncompressed_bits = 0;

        if ((outputsamples * channels * infosamplesize) >> 3 >
            (uint32_t)(alac->input_end - alac->input_buffer))
            return ALAC_ERR_DATA;

        for (i = 0; i < (int)outputsamples; i++)
        {
            for (ch = 0; ch < channels; ch++)
            {
                int32_t audiobits = readbits(alac, infosamplesize);
                outputbuffer[ch][i] = SIGN_EXTENDED32(audiobits, infosamplesize);
            }
        }
    }

    yield();

    /* Scale everything to ALAC_OUTPUT_DEPTH */
    if (!uncompressed_bits && infosamplesize <= ALAC_OUTPUT_DEPTH)
    {
        const int scale = ALAC_OUTPUT_DEPTH - infosamplesize;

        if (channels == 2 && interlacing_leftweight)
            decorrelate_stereo(outputbuffer[0], outputbuffer[1], outputsamples,
                               interlacing_shift, interlacing_leftweight, scale);
        else
        {
            for (ch = 0; ch < channels; ch++)
                scale_samples(outputbuffer[ch], outputsamples, scale);
        }
    }
    else
    {
        const int up = MAX(ALAC_OUTPUT_DEPTH - infosamplesize, 0);
        const int down = MAX(infosamplesize - ALAC_OUTPUT_DEPTH, 0);

        if (channels == 2 && interlacing_leftweight)
            decorrelate_stereo(outputbuffer[0], outputbuffer[1], outputsamples,
                               interlacing_shift, interlacing_leftweight, 0);

        if (channels == 2 && uncompressed_bits == 8 && down == 0)
            append_low_bytes(outputbuffer[0], outputbuffer[1], outputsamples,
                             lowbits.input_buffer,
                             lowbits.input_buffer_bitaccumulator, up);
        else for (i = 0; i < (int)outputsamples; i++)
        {
            for (ch = 0; ch < channels; ch++)
            {
                int32_t sample = outputbuffer[ch][i];
                if (uncompressed_bits)
                    sample = (sample << uncompressed_bits) |
                             readbits(&lowbits, uncompressed_bits);
                outputbuffer[ch][i] = (sample << up) >> down;
            }
        }
    }

    /* Output mono data as stereo */
    if (channels == 1)
        memcpy(outputbuffer[1], outputbuffer[0],
               outputsamples * sizeof(outputbuffer[0][0]));

    return outputsamples;
}

int alac_decode_frame(alac_file *alac,
                      unsigned char *inbuffer,
                      size_t insize,
                      int32_t outputbuffer[ALAC_MAX_CHANNELS][ALAC_BLOCKSIZE],
                      void (*yield)(void))
{
    int element;
    int outputsamples;

    /* setup the stream */
    alac->input_buffer = inbuffer;
    alac->input_end = inbuffer + insize;
    alac->input_buffer_bitaccumulator = 0;
    alac->bytes_consumed = 0;

    element = readbits(alac, 3);

    /* 0 is a single channel, 1 a channel pair */
    if (element > 1)
        return ALAC_ERR_UNSUPPORTED;

    outputsamples = decode_frame(alac, outputbuffer, element + 1, yield);

    if (outputsamples > 0)
    {
        /* calculate consumed bytes, including the 3 bit end tag */
        alac->bytes_consumed = (int)(alac->input_buffer - inbuffer);
        alac->bytes_consumed += (alac->input_buffer_bitaccumulator>5) ? 2 : 1;
    }

    return outputsamples;
}

/* rockbox: not used
void create_alac(int samplesize, int numchannels, alac_file* alac)
{
    alac->samplesize = samplesize;
    alac->numchannels = numchannels;
    alac->bytespersample = (samplesize / 8) * numchannels;
} */
