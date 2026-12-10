#if defined(__aarch64__) // || defined(_M_ARM64)
#include "arm_sve.h"
#include "NextStartCode.h"

size_t NextStartCodeSVE(const uint8_t *pdatain, size_t datasize, uint32_t& bitBfr, bool& found_start_code)
{
    if (datasize == 0)
    {
        found_start_code = false;
        return 0;
    }

    constexpr size_t carry_byte_count = 2;
    const size_t carry_end = datasize < carry_byte_count ? datasize : carry_byte_count;
    size_t i = 0;
    uint32_t bfr = bitBfr;
    for (; i < carry_end; ++i)
    {
        bfr = (bfr << 8) | pdatain[i];
        if ((bfr & 0x00ffffffu) == 1u)
        {
            found_start_code = true;
            bitBfr = 1;
            return i + 1;
        }
    }

    if (datasize <= carry_byte_count)
    {
        bitBfr = (datasize == 1) ? bfr : (bfr & 0xffffu);
        found_start_code = false;
        return datasize;
    }

    const size_t lanes = svcntb();
    const svbool_t pred = svptrue_b8();
    const svuint8_t v0n = svindex_u8(0, 1);

    svuint8_t vdata = svld1_u8(svwhilelt_b8_u64(0, datasize), pdatain);
    const size_t lookahead_distance = lanes - carry_byte_count;

    // i is the first candidate end-byte index. Both lookahead loads must fit.
    for (; datasize - i >= 3 * lanes - carry_byte_count; i += 2 * lanes)
    {
        for (size_t c = 0; c < 2; ++c)
        {
            const svuint8_t vdata_next = svld1_u8(pred, &pdatain[i + c * lanes + lookahead_distance]);
            const svuint8_t vnext1 = svext_u8(vdata, vdata_next, 1);
            const svuint8_t vnext2 = svext_u8(vdata, vdata_next, 2);
            const svuint8_t vzero_pair = svorr_u8_x(pred, vdata, vnext1);
            const svbool_t eligible = svcmpeq_n_u8(pred, vzero_pair, 0);
            const svbool_t vmask = svcmpeq_n_u8(eligible, vnext2, 1);

            if (svptest_any(eligible, vmask))
            {
                const uint8_t offset = svminv_u8(vmask, v0n);
                found_start_code = true;
                bitBfr = 1;
                return i + c * lanes + offset + 1;
            }
            vdata = vdata_next;
        }
    }

    const size_t lookahead_bound = datasize > lookahead_distance ? datasize - lookahead_distance : 0;
    for (; i < datasize; i += lanes)
    {
        const svbool_t tail = svwhilelt_b8_u64(i, datasize);
        const svbool_t pred_next = svwhilelt_b8_u64(i, lookahead_bound);
        svuint8_t vdata_next = svdup_n_u8(0);
        if (svptest_any(pred, pred_next))
            vdata_next = svld1_u8(pred_next, &pdatain[i + lookahead_distance]);
        const svuint8_t vnext1 = svext_u8(vdata, vdata_next, 1);
        const svuint8_t vnext2 = svext_u8(vdata, vdata_next, 2);
        const svuint8_t vzero_pair = svorr_u8_x(pred, vdata, vnext1);
        const svbool_t eligible = svcmpeq_n_u8(tail, vzero_pair, 0);
        const svbool_t vmask = svcmpeq_n_u8(eligible, vnext2, 1);

        if (svptest_any(eligible, vmask))
        {
            const uint8_t offset = svminv_u8(vmask, v0n);
            found_start_code = true;
            bitBfr = 1;
            return i + offset + 1;
        }
        if (datasize - i <= lanes)
            break;
        vdata = vdata_next;
    }

    bitBfr = (static_cast<uint32_t>(pdatain[datasize - 2]) << 8) | pdatain[datasize - 1];
    found_start_code = false;
    return datasize;
}
#endif
