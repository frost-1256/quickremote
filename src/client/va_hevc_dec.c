#define _GNU_SOURCE
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <linux/dma-buf.h>

#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_dec_hevc.h>
#include <va/va_vpp.h>
#include <drm_fourcc.h>

#include "va_hevc_dec.h"

#define QR_SURFACE_POOL_SIZE 16
#define QR_MAX_STRPS         64
#define QR_MAX_SLICES        16

static uint64_t mono_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

// ---------------------------------------------------------------------------
// RBSP Bitstream Reader (strips 0x00 0x00 0x03 emulation prevention bytes)
// ---------------------------------------------------------------------------

typedef struct {
    const uint8_t *raw;
    uint32_t       raw_len;
    uint32_t       raw_pos;
    uint32_t       rbsp_bytes_read;
    uint32_t       emu_prev_count;
    uint32_t       zero_run;
    uint8_t        cur_byte;
    uint8_t        bits_left;
    bool           eof;
} BitReader;

static void br_init(BitReader *br, const uint8_t *data, uint32_t len) {
    memset(br, 0, sizeof(*br));
    br->raw     = data;
    br->raw_len = len;
}

static bool br_next_byte(BitReader *br) {
    while (br->raw_pos < br->raw_len) {
        uint8_t b = br->raw[br->raw_pos++];
        if (br->zero_run == 2 && b == 0x03) {
            br->emu_prev_count++;
            br->zero_run = 0;
            continue;
        }
        if (b == 0x00) br->zero_run++;
        else br->zero_run = 0;
        br->cur_byte  = b;
        br->bits_left = 8;
        br->rbsp_bytes_read++;
        return true;
    }
    br->eof = true;
    br->cur_byte = 0;
    br->bits_left = 0;
    return false;
}

static uint32_t br_read_bits(BitReader *br, uint32_t n) {
    uint32_t val = 0;
    while (n > 0) {
        if (br->bits_left == 0) {
            if (!br_next_byte(br)) return n < 32 ? val << n : 0;
        }
        uint32_t take = n < br->bits_left ? n : br->bits_left;
        uint8_t shift = br->bits_left - take;
        uint8_t mask  = (uint8_t)((1u << take) - 1u);
        val = (val << take) | ((br->cur_byte >> shift) & mask);
        br->bits_left -= (uint8_t)take;
        n -= take;
    }
    return val;
}

static uint32_t br_read_u1(BitReader *br) { return br_read_bits(br, 1); }

static uint32_t br_read_ue(BitReader *br) {
    uint32_t zeros = 0;
    while (!br->eof && br_read_u1(br) == 0 && zeros < 31) zeros++;
    if (zeros == 0) return 0;
    return ((1u << zeros) - 1u) + br_read_bits(br, zeros);
}

static int32_t br_read_se(BitReader *br) {
    uint32_t v = br_read_ue(br);
    int32_t mag = (int32_t)((v + 1u) >> 1);
    return (v & 1u) ? mag : -mag;
}

static void br_byte_align(BitReader *br) {
    // HEVC byte_alignment(): 1 bit equal to 1, followed by 0 bits until byte-aligned
    (void)br_read_u1(br);
    if (br->bits_left > 0) {
        (void)br_read_bits(br, br->bits_left);
    }
}

static uint32_t br_bits_consumed(const BitReader *br) {
    return br->rbsp_bytes_read * 8u - br->bits_left;
}

// ---------------------------------------------------------------------------
// Minimal HEVC SPS / PPS / StRefPicSet structures
// ---------------------------------------------------------------------------

typedef struct {
    uint8_t num_neg;
    uint8_t num_pos;
    int32_t delta_poc_s0[16];
    uint8_t used_s0[16];
    int32_t delta_poc_s1[16];
    uint8_t used_s1[16];
} HevcStRps;

typedef struct {
    bool     valid;
    uint8_t  sps_id;
    uint8_t  chroma_format_idc;
    uint8_t  separate_colour_plane_flag;
    uint16_t pic_width_in_luma_samples;
    uint16_t pic_height_in_luma_samples;
    uint16_t crop_left, crop_right, crop_top, crop_bottom;
    uint8_t  bit_depth_luma_minus8;
    uint8_t  bit_depth_chroma_minus8;
    uint8_t  log2_max_pic_order_cnt_lsb_minus4;
    uint8_t  sps_max_dec_pic_buffering_minus1;
    uint8_t  sps_max_num_reorder_pics;
    uint8_t  log2_min_luma_coding_block_size_minus3;
    uint8_t  log2_diff_max_min_luma_coding_block_size;
    uint8_t  log2_min_luma_transform_block_size_minus2;
    uint8_t  log2_diff_max_min_luma_transform_block_size;
    uint8_t  max_transform_hierarchy_depth_inter;
    uint8_t  max_transform_hierarchy_depth_intra;
    uint8_t  scaling_list_enabled_flag;
    uint8_t  amp_enabled_flag;
    uint8_t  sample_adaptive_offset_enabled_flag;
    uint8_t  pcm_enabled_flag;
    uint8_t  pcm_sample_bit_depth_luma_minus1;
    uint8_t  pcm_sample_bit_depth_chroma_minus1;
    uint8_t  log2_min_pcm_luma_coding_block_size_minus3;
    uint8_t  log2_diff_max_min_pcm_luma_coding_block_size;
    uint8_t  pcm_loop_filter_disabled_flag;
    uint8_t  num_short_term_ref_pic_sets;
    HevcStRps st_rps[QR_MAX_STRPS];
    uint8_t  long_term_ref_pics_present_flag;
    uint8_t  num_long_term_ref_pics_sps;
    uint32_t lt_ref_pic_poc_lsb_sps[32];
    uint8_t  used_by_curr_pic_lt_sps_flag[32];
    uint8_t  sps_temporal_mvp_enabled_flag;
    uint8_t  strong_intra_smoothing_enabled_flag;

    // Range extension flags
    uint8_t  transform_skip_rotation_enabled_flag;
    uint8_t  transform_skip_context_enabled_flag;
    uint8_t  implicit_rdpcm_enabled_flag;
    uint8_t  explicit_rdpcm_enabled_flag;
    uint8_t  extended_precision_processing_flag;
    uint8_t  intra_smoothing_disabled_flag;
    uint8_t  high_precision_offsets_enabled_flag;
    uint8_t  persistent_rice_adaptation_enabled_flag;
    uint8_t  cabac_bypass_alignment_enabled_flag;

    // VUI color metadata (prevents Limited/Full range black crush in VPP)
    uint8_t  video_full_range_flag;
} HevcSps;

typedef struct {
    bool     valid;
    uint8_t  pps_id;
    uint8_t  sps_id;
    uint8_t  dependent_slice_segments_enabled_flag;
    uint8_t  output_flag_present_flag;
    uint8_t  num_extra_slice_header_bits;
    uint8_t  sign_data_hiding_enabled_flag;
    uint8_t  cabac_init_present_flag;
    uint8_t  num_ref_idx_l0_default_active_minus1;
    uint8_t  num_ref_idx_l1_default_active_minus1;
    int8_t   init_qp_minus26;
    uint8_t  constrained_intra_pred_flag;
    uint8_t  transform_skip_enabled_flag;
    uint8_t  cu_qp_delta_enabled_flag;
    uint8_t  diff_cu_qp_delta_depth;
    int8_t   pps_cb_qp_offset;
    int8_t   pps_cr_qp_offset;
    uint8_t  pps_slice_chroma_qp_offsets_present_flag;
    uint8_t  weighted_pred_flag;
    uint8_t  weighted_bipred_flag;
    uint8_t  transquant_bypass_enabled_flag;
    uint8_t  tiles_enabled_flag;
    uint8_t  entropy_coding_sync_enabled_flag;
    uint8_t  num_tile_columns_minus1;
    uint8_t  num_tile_rows_minus1;
    uint8_t  uniform_spacing_flag;
    uint16_t column_width_minus1[19];
    uint16_t row_height_minus1[21];
    uint8_t  loop_filter_across_tiles_enabled_flag;
    uint8_t  pps_loop_filter_across_slices_enabled_flag;
    uint8_t  deblocking_filter_control_present_flag;
    uint8_t  deblocking_filter_override_enabled_flag;
    uint8_t  pps_deblocking_filter_disabled_flag;
    int8_t   pps_beta_offset_div2;
    int8_t   pps_tc_offset_div2;
    uint8_t  lists_modification_present_flag;
    uint8_t  log2_parallel_merge_level_minus2;
    uint8_t  slice_segment_header_extension_present_flag;

    // Range extension fields
    uint8_t  log2_max_transform_skip_block_size_minus2;
    uint8_t  cross_component_prediction_enabled_flag;
    uint8_t  chroma_qp_offset_list_enabled_flag;
    uint8_t  diff_cu_chroma_qp_offset_depth;
    uint8_t  chroma_qp_offset_list_len_minus1;
    int8_t   cb_qp_offset_list[6];
    int8_t   cr_qp_offset_list[6];
    uint8_t  log2_sao_offset_scale_luma;
    uint8_t  log2_sao_offset_scale_chroma;
} HevcPps;

// ---------------------------------------------------------------------------
// HEVC Syntax Parsers (ProfileTierLevel, StRefPicSet, VUI, SPS, PPS)
// ---------------------------------------------------------------------------

static void skip_profile_tier_level(BitReader *br, uint32_t max_sub_layers_minus1) {
    (void)br_read_bits(br, 2);  // general_profile_space
    (void)br_read_u1(br);       // general_tier_flag
    (void)br_read_bits(br, 5);  // general_profile_idc
    (void)br_read_bits(br, 32); // general_profile_compatibility_flag
    (void)br_read_bits(br, 16); // constraint flags (48 bits total)
    (void)br_read_bits(br, 32);
    (void)br_read_bits(br, 8);  // general_level_idc

    uint8_t sub_profile[8] = {0};
    uint8_t sub_level[8]   = {0};
    for (uint32_t i = 0; i < max_sub_layers_minus1 && i < 8; i++) {
        sub_profile[i] = (uint8_t)br_read_u1(br);
        sub_level[i]   = (uint8_t)br_read_u1(br);
    }
    if (max_sub_layers_minus1 > 0) {
        for (uint32_t i = max_sub_layers_minus1; i < 8; i++) (void)br_read_bits(br, 2);
    }
    for (uint32_t i = 0; i < max_sub_layers_minus1 && i < 8; i++) {
        if (sub_profile[i]) {
            (void)br_read_bits(br, 8);
            (void)br_read_bits(br, 32);
            (void)br_read_bits(br, 16);
            (void)br_read_bits(br, 32);
        }
        if (sub_level[i]) (void)br_read_bits(br, 8);
    }
}

static void skip_scaling_list_data(BitReader *br) {
    for (int size_id = 0; size_id < 4; size_id++) {
        int step = (size_id == 3) ? 3 : 1;
        for (int mat_id = 0; mat_id < 6; mat_id += step) {
            if (!br_read_u1(br)) {
                (void)br_read_ue(br);
            } else {
                int coef_num = (1 << (4 + (size_id << 1)));
                if (coef_num > 64) coef_num = 64;
                if (size_id > 1) (void)br_read_se(br);
                for (int i = 0; i < coef_num; i++) (void)br_read_se(br);
            }
        }
    }
}

static void parse_st_ref_pic_set(
    BitReader *br,
    uint32_t st_rps_idx,
    uint32_t num_st_rps,
    const HevcStRps *prev_sets,
    HevcStRps *out
) {
    memset(out, 0, sizeof(*out));
    uint32_t inter_pred = (st_rps_idx != 0) ? br_read_u1(br) : 0;
    if (inter_pred) {
        uint32_t delta_idx_minus1 = (st_rps_idx == num_st_rps) ? br_read_ue(br) : 0;
        uint32_t ref_idx = st_rps_idx - (delta_idx_minus1 + 1);
        uint32_t delta_rps_sign = br_read_u1(br);
        uint32_t abs_delta_rps_minus1 = br_read_ue(br);
        int32_t delta_rps = (1 - 2 * (int32_t)delta_rps_sign) * ((int32_t)abs_delta_rps_minus1 + 1);

        const HevcStRps *ref = &prev_sets[ref_idx];
        uint32_t ref_total = (uint32_t)ref->num_neg + (uint32_t)ref->num_pos;
        uint8_t used_flag[32] = {0};
        uint8_t use_delta[32] = {0};
        for (uint32_t j = 0; j <= ref_total && j < 32; j++) {
            used_flag[j] = (uint8_t)br_read_u1(br);
            use_delta[j] = used_flag[j] ? 1 : (uint8_t)br_read_u1(br);
        }

        // Derive negative & positive delta POCs per H.265 7.4.8
        int32_t i_neg = 0;
        for (int32_t j = (int32_t)ref->num_pos - 1; j >= 0; j--) {
            int32_t dpoc = ref->delta_poc_s1[j] + delta_rps;
            if (dpoc < 0 && use_delta[ref->num_neg + (uint32_t)j]) {
                out->delta_poc_s0[i_neg] = dpoc;
                out->used_s0[i_neg]      = used_flag[ref->num_neg + (uint32_t)j];
                i_neg++;
            }
        }
        if (delta_rps < 0 && use_delta[ref_total]) {
            out->delta_poc_s0[i_neg] = delta_rps;
            out->used_s0[i_neg]      = used_flag[ref_total];
            i_neg++;
        }
        for (uint32_t j = 0; j < ref->num_neg; j++) {
            int32_t dpoc = ref->delta_poc_s0[j] + delta_rps;
            if (dpoc < 0 && use_delta[j]) {
                out->delta_poc_s0[i_neg] = dpoc;
                out->used_s0[i_neg]      = used_flag[j];
                i_neg++;
            }
        }
        out->num_neg = (uint8_t)i_neg;

        int32_t i_pos = 0;
        for (int32_t j = (int32_t)ref->num_neg - 1; j >= 0; j--) {
            int32_t dpoc = ref->delta_poc_s0[j] + delta_rps;
            if (dpoc > 0 && use_delta[(uint32_t)j]) {
                out->delta_poc_s1[i_pos] = dpoc;
                out->used_s1[i_pos]      = used_flag[(uint32_t)j];
                i_pos++;
            }
        }
        if (delta_rps > 0 && use_delta[ref_total]) {
            out->delta_poc_s1[i_pos] = delta_rps;
            out->used_s1[i_pos]      = used_flag[ref_total];
            i_pos++;
        }
        for (uint32_t j = 0; j < ref->num_pos; j++) {
            int32_t dpoc = ref->delta_poc_s1[j] + delta_rps;
            if (dpoc > 0 && use_delta[ref->num_neg + j]) {
                out->delta_poc_s1[i_pos] = dpoc;
                out->used_s1[i_pos]      = used_flag[ref->num_neg + j];
                i_pos++;
            }
        }
        out->num_pos = (uint8_t)i_pos;
    } else {
        uint32_t n_neg = br_read_ue(br);
        uint32_t n_pos = br_read_ue(br);
        out->num_neg = (uint8_t)(n_neg < 16 ? n_neg : 16);
        out->num_pos = (uint8_t)(n_pos < 16 ? n_pos : 16);
        int32_t prev = 0;
        for (uint32_t i = 0; i < n_neg; i++) {
            int32_t d = (int32_t)br_read_ue(br) + 1;
            uint8_t u = (uint8_t)br_read_u1(br);
            prev -= d;
            if (i < 16) { out->delta_poc_s0[i] = prev; out->used_s0[i] = u; }
        }
        prev = 0;
        for (uint32_t i = 0; i < n_pos; i++) {
            int32_t d = (int32_t)br_read_ue(br) + 1;
            uint8_t u = (uint8_t)br_read_u1(br);
            prev += d;
            if (i < 16) { out->delta_poc_s1[i] = prev; out->used_s1[i] = u; }
        }
    }
}

static void skip_hrd_parameters(BitReader *br, bool common_inf, uint32_t max_sub_layers_minus1) {
    uint8_t nal_hrd = 0, vcl_hrd = 0, sub_pic = 0;
    if (common_inf) {
        nal_hrd = (uint8_t)br_read_u1(br);
        vcl_hrd = (uint8_t)br_read_u1(br);
        if (nal_hrd || vcl_hrd) {
            sub_pic = (uint8_t)br_read_u1(br);
            if (sub_pic) (void)br_read_bits(br, 19);
            (void)br_read_bits(br, 8);
            if (sub_pic) (void)br_read_bits(br, 4);
            (void)br_read_bits(br, 15);
        }
    }
    for (uint32_t i = 0; i <= max_sub_layers_minus1; i++) {
        uint8_t fixed = (uint8_t)br_read_u1(br);
        uint8_t fixed_within = fixed ? 1 : (uint8_t)br_read_u1(br);
        uint8_t low_delay = 0;
        uint32_t cpb_cnt = 0;
        if (fixed_within) (void)br_read_ue(br);
        else low_delay = (uint8_t)br_read_u1(br);
        if (!low_delay) cpb_cnt = br_read_ue(br);
        if (nal_hrd) {
            for (uint32_t c = 0; c <= cpb_cnt; c++) {
                (void)br_read_ue(br); (void)br_read_ue(br);
                if (sub_pic) { (void)br_read_ue(br); (void)br_read_ue(br); }
                (void)br_read_u1(br);
            }
        }
        if (vcl_hrd) {
            for (uint32_t c = 0; c <= cpb_cnt; c++) {
                (void)br_read_ue(br); (void)br_read_ue(br);
                if (sub_pic) { (void)br_read_ue(br); (void)br_read_ue(br); }
                (void)br_read_u1(br);
            }
        }
    }
}

static void parse_vui_parameters(BitReader *br, uint32_t max_sub_layers_minus1, HevcSps *sps) {
    if (br_read_u1(br)) { // aspect_ratio_info_present_flag
        if (br_read_bits(br, 8) == 255) { (void)br_read_bits(br, 32); }
    }
    if (br_read_u1(br)) (void)br_read_u1(br); // overscan
    if (br_read_u1(br)) { // video_signal_type_present_flag
        (void)br_read_bits(br, 3); // video_format
        sps->video_full_range_flag = (uint8_t)br_read_u1(br);
        if (br_read_u1(br)) (void)br_read_bits(br, 24); // colour_description
    }
    if (br_read_u1(br)) { (void)br_read_ue(br); (void)br_read_ue(br); } // chroma_loc
    (void)br_read_bits(br, 3); // neutral_chroma, field_seq, frame_field_info
    if (br_read_u1(br)) { // default_display_window
        (void)br_read_ue(br); (void)br_read_ue(br); (void)br_read_ue(br); (void)br_read_ue(br);
    }
    if (br_read_u1(br)) { // vui_timing_info_present_flag
        (void)br_read_bits(br, 32);
        (void)br_read_bits(br, 32);
        if (br_read_u1(br)) (void)br_read_ue(br);
        if (br_read_u1(br)) skip_hrd_parameters(br, true, max_sub_layers_minus1);
    }
    if (br_read_u1(br)) { // bitstream_restriction_flag
        (void)br_read_bits(br, 3);
        (void)br_read_ue(br); (void)br_read_ue(br); (void)br_read_ue(br);
        (void)br_read_ue(br); (void)br_read_ue(br);
    }
}

static bool parse_sps(const uint8_t *nal, uint32_t len, HevcSps *sps) {
    if (len < 4) return false;
    BitReader br;
    br_init(&br, nal + 2, len - 2);
    memset(sps, 0, sizeof(*sps));

    (void)br_read_bits(&br, 4); // sps_video_parameter_set_id
    uint32_t max_sub_layers_minus1 = br_read_bits(&br, 3);
    (void)br_read_u1(&br);      // sps_temporal_id_nesting_flag
    skip_profile_tier_level(&br, max_sub_layers_minus1);

    sps->sps_id            = (uint8_t)br_read_ue(&br);
    sps->chroma_format_idc = (uint8_t)br_read_ue(&br);
    if (sps->chroma_format_idc == 3) {
        sps->separate_colour_plane_flag = (uint8_t)br_read_u1(&br);
    }
    sps->pic_width_in_luma_samples  = (uint16_t)br_read_ue(&br);
    sps->pic_height_in_luma_samples = (uint16_t)br_read_ue(&br);
    if (br_read_u1(&br)) { // conformance_window_flag
        uint32_t sub_w = (sps->chroma_format_idc == 1 || sps->chroma_format_idc == 2) ? 2 : 1;
        uint32_t sub_h = (sps->chroma_format_idc == 1) ? 2 : 1;
        sps->crop_left   = (uint16_t)(br_read_ue(&br) * sub_w);
        sps->crop_right  = (uint16_t)(br_read_ue(&br) * sub_w);
        sps->crop_top    = (uint16_t)(br_read_ue(&br) * sub_h);
        sps->crop_bottom = (uint16_t)(br_read_ue(&br) * sub_h);
    }
    sps->bit_depth_luma_minus8              = (uint8_t)br_read_ue(&br);
    sps->bit_depth_chroma_minus8            = (uint8_t)br_read_ue(&br);
    sps->log2_max_pic_order_cnt_lsb_minus4  = (uint8_t)br_read_ue(&br);

    uint32_t sub_ord = br_read_u1(&br);
    for (uint32_t i = sub_ord ? 0 : max_sub_layers_minus1; i <= max_sub_layers_minus1; i++) {
        sps->sps_max_dec_pic_buffering_minus1 = (uint8_t)br_read_ue(&br);
        sps->sps_max_num_reorder_pics         = (uint8_t)br_read_ue(&br);
        (void)br_read_ue(&br); // sps_max_latency_increase_plus1
    }

    sps->log2_min_luma_coding_block_size_minus3      = (uint8_t)br_read_ue(&br);
    sps->log2_diff_max_min_luma_coding_block_size    = (uint8_t)br_read_ue(&br);
    sps->log2_min_luma_transform_block_size_minus2   = (uint8_t)br_read_ue(&br);
    sps->log2_diff_max_min_luma_transform_block_size = (uint8_t)br_read_ue(&br);
    sps->max_transform_hierarchy_depth_inter         = (uint8_t)br_read_ue(&br);
    sps->max_transform_hierarchy_depth_intra         = (uint8_t)br_read_ue(&br);

    sps->scaling_list_enabled_flag = (uint8_t)br_read_u1(&br);
    if (sps->scaling_list_enabled_flag && br_read_u1(&br)) {
        skip_scaling_list_data(&br);
    }
    sps->amp_enabled_flag                    = (uint8_t)br_read_u1(&br);
    sps->sample_adaptive_offset_enabled_flag = (uint8_t)br_read_u1(&br);
    sps->pcm_enabled_flag                    = (uint8_t)br_read_u1(&br);
    if (sps->pcm_enabled_flag) {
        sps->pcm_sample_bit_depth_luma_minus1             = (uint8_t)br_read_bits(&br, 4);
        sps->pcm_sample_bit_depth_chroma_minus1           = (uint8_t)br_read_bits(&br, 4);
        sps->log2_min_pcm_luma_coding_block_size_minus3   = (uint8_t)br_read_ue(&br);
        sps->log2_diff_max_min_pcm_luma_coding_block_size = (uint8_t)br_read_ue(&br);
        sps->pcm_loop_filter_disabled_flag                = (uint8_t)br_read_u1(&br);
    }

    uint32_t num_strps = br_read_ue(&br);
    if (num_strps > QR_MAX_STRPS) return false;
    sps->num_short_term_ref_pic_sets = (uint8_t)num_strps;
    for (uint32_t i = 0; i < num_strps; i++) {
        parse_st_ref_pic_set(&br, i, num_strps, sps->st_rps, &sps->st_rps[i]);
    }

    sps->long_term_ref_pics_present_flag = (uint8_t)br_read_u1(&br);
    if (sps->long_term_ref_pics_present_flag) {
        uint32_t nlt = br_read_ue(&br);
        sps->num_long_term_ref_pics_sps = (uint8_t)(nlt < 32 ? nlt : 32);
        uint32_t poc_bits = (uint32_t)sps->log2_max_pic_order_cnt_lsb_minus4 + 4;
        for (uint32_t i = 0; i < nlt; i++) {
            uint32_t lsb = br_read_bits(&br, poc_bits);
            uint8_t used = (uint8_t)br_read_u1(&br);
            if (i < 32) {
                sps->lt_ref_pic_poc_lsb_sps[i] = lsb;
                sps->used_by_curr_pic_lt_sps_flag[i] = used;
            }
        }
    }
    sps->sps_temporal_mvp_enabled_flag       = (uint8_t)br_read_u1(&br);
    sps->strong_intra_smoothing_enabled_flag = (uint8_t)br_read_u1(&br);

    if (br_read_u1(&br)) { // vui_parameters_present_flag
        parse_vui_parameters(&br, max_sub_layers_minus1, sps);
    }
    if (br_read_u1(&br)) { // sps_extension_present_flag
        uint8_t range_ext = (uint8_t)br_read_u1(&br);
        (void)br_read_bits(&br, 7);
        if (range_ext) {
            sps->transform_skip_rotation_enabled_flag    = (uint8_t)br_read_u1(&br);
            sps->transform_skip_context_enabled_flag     = (uint8_t)br_read_u1(&br);
            sps->implicit_rdpcm_enabled_flag             = (uint8_t)br_read_u1(&br);
            sps->explicit_rdpcm_enabled_flag             = (uint8_t)br_read_u1(&br);
            sps->extended_precision_processing_flag      = (uint8_t)br_read_u1(&br);
            sps->intra_smoothing_disabled_flag           = (uint8_t)br_read_u1(&br);
            sps->high_precision_offsets_enabled_flag     = (uint8_t)br_read_u1(&br);
            sps->persistent_rice_adaptation_enabled_flag = (uint8_t)br_read_u1(&br);
            sps->cabac_bypass_alignment_enabled_flag     = (uint8_t)br_read_u1(&br);
        }
    }

    sps->valid = !br.eof && sps->pic_width_in_luma_samples > sps->crop_left + sps->crop_right &&
                 sps->pic_height_in_luma_samples > sps->crop_top + sps->crop_bottom &&
                 sps->log2_max_pic_order_cnt_lsb_minus4 <= 12;
    return sps->valid;
}

static bool parse_pps(const uint8_t *nal, uint32_t len, HevcPps *pps) {
    if (len < 3) return false;
    BitReader br;
    br_init(&br, nal + 2, len - 2);
    memset(pps, 0, sizeof(*pps));

    pps->pps_id                                = (uint8_t)br_read_ue(&br);
    pps->sps_id                                = (uint8_t)br_read_ue(&br);
    pps->dependent_slice_segments_enabled_flag = (uint8_t)br_read_u1(&br);
    pps->output_flag_present_flag              = (uint8_t)br_read_u1(&br);
    pps->num_extra_slice_header_bits           = (uint8_t)br_read_bits(&br, 3);
    pps->sign_data_hiding_enabled_flag         = (uint8_t)br_read_u1(&br);
    pps->cabac_init_present_flag               = (uint8_t)br_read_u1(&br);
    pps->num_ref_idx_l0_default_active_minus1  = (uint8_t)br_read_ue(&br);
    pps->num_ref_idx_l1_default_active_minus1  = (uint8_t)br_read_ue(&br);
    pps->init_qp_minus26                       = (int8_t)br_read_se(&br);
    pps->constrained_intra_pred_flag           = (uint8_t)br_read_u1(&br);
    pps->transform_skip_enabled_flag           = (uint8_t)br_read_u1(&br);
    pps->cu_qp_delta_enabled_flag              = (uint8_t)br_read_u1(&br);
    if (pps->cu_qp_delta_enabled_flag) {
        pps->diff_cu_qp_delta_depth = (uint8_t)br_read_ue(&br);
    }
    pps->pps_cb_qp_offset                        = (int8_t)br_read_se(&br);
    pps->pps_cr_qp_offset                        = (int8_t)br_read_se(&br);
    pps->pps_slice_chroma_qp_offsets_present_flag = (uint8_t)br_read_u1(&br);
    pps->weighted_pred_flag                      = (uint8_t)br_read_u1(&br);
    pps->weighted_bipred_flag                    = (uint8_t)br_read_u1(&br);
    pps->transquant_bypass_enabled_flag          = (uint8_t)br_read_u1(&br);
    pps->tiles_enabled_flag                      = (uint8_t)br_read_u1(&br);
    pps->entropy_coding_sync_enabled_flag        = (uint8_t)br_read_u1(&br);
    if (pps->tiles_enabled_flag) {
        pps->num_tile_columns_minus1 = (uint8_t)br_read_ue(&br);
        pps->num_tile_rows_minus1    = (uint8_t)br_read_ue(&br);
        pps->uniform_spacing_flag    = (uint8_t)br_read_u1(&br);
        if (!pps->uniform_spacing_flag) {
            for (uint32_t i = 0; i < pps->num_tile_columns_minus1 && i < 19; i++)
                pps->column_width_minus1[i] = (uint16_t)br_read_ue(&br);
            for (uint32_t i = 0; i < pps->num_tile_rows_minus1 && i < 21; i++)
                pps->row_height_minus1[i] = (uint16_t)br_read_ue(&br);
        }
        pps->loop_filter_across_tiles_enabled_flag = (uint8_t)br_read_u1(&br);
    } else {
        pps->loop_filter_across_tiles_enabled_flag = 1;
    }
    pps->pps_loop_filter_across_slices_enabled_flag = (uint8_t)br_read_u1(&br);
    pps->deblocking_filter_control_present_flag     = (uint8_t)br_read_u1(&br);
    if (pps->deblocking_filter_control_present_flag) {
        pps->deblocking_filter_override_enabled_flag = (uint8_t)br_read_u1(&br);
        pps->pps_deblocking_filter_disabled_flag     = (uint8_t)br_read_u1(&br);
        if (!pps->pps_deblocking_filter_disabled_flag) {
            pps->pps_beta_offset_div2 = (int8_t)br_read_se(&br);
            pps->pps_tc_offset_div2   = (int8_t)br_read_se(&br);
        }
    }
    if (br_read_u1(&br)) { // pps_scaling_list_data_present_flag
        skip_scaling_list_data(&br);
    }
    pps->lists_modification_present_flag             = (uint8_t)br_read_u1(&br);
    pps->log2_parallel_merge_level_minus2            = (uint8_t)br_read_ue(&br);
    pps->slice_segment_header_extension_present_flag = (uint8_t)br_read_u1(&br);
    if (br_read_u1(&br)) { // pps_extension_present_flag
        uint8_t range_ext = (uint8_t)br_read_u1(&br);
        (void)br_read_bits(&br, 7);
        if (range_ext) {
            if (pps->transform_skip_enabled_flag) {
                pps->log2_max_transform_skip_block_size_minus2 = (uint8_t)br_read_ue(&br);
            }
            pps->cross_component_prediction_enabled_flag = (uint8_t)br_read_u1(&br);
            pps->chroma_qp_offset_list_enabled_flag      = (uint8_t)br_read_u1(&br);
            if (pps->chroma_qp_offset_list_enabled_flag) {
                pps->diff_cu_chroma_qp_offset_depth  = (uint8_t)br_read_ue(&br);
                pps->chroma_qp_offset_list_len_minus1 = (uint8_t)br_read_ue(&br);
                for (uint32_t i = 0; i <= pps->chroma_qp_offset_list_len_minus1 && i < 6; i++) {
                    pps->cb_qp_offset_list[i] = (int8_t)br_read_se(&br);
                    pps->cr_qp_offset_list[i] = (int8_t)br_read_se(&br);
                }
            }
            pps->log2_sao_offset_scale_luma   = (uint8_t)br_read_ue(&br);
            pps->log2_sao_offset_scale_chroma = (uint8_t)br_read_ue(&br);
        }
    }

    if (br.eof) return false;
    pps->valid = true;
    return true;
}

// ---------------------------------------------------------------------------
// VA-API Surface Pool + DPB + Optional VeBox/SFC Pipeline
// ---------------------------------------------------------------------------

typedef struct {
    VASurfaceID surface;
    int         dmabuf_fd;
    uint32_t    drm_format;
    uint64_t    drm_modifier;
    uint32_t    num_planes;
    uint32_t    offset[4];
    uint32_t    pitch[4];
    // DPB tracking
    bool        in_dpb;
    bool        is_long_term;
    int32_t     poc;
} PoolSlot;

struct QrVaHevcDecoder {
    int        drm_fd;
    VADisplay  va_dpy;

    VAConfigID  dec_cfg;
    VAContextID dec_ctx;
    bool        is_rext; // true when 4:4:4 (VAProfileHEVCMain444)

    uint32_t    coded_w;
    uint32_t    coded_h;
    uint32_t    disp_w;
    uint32_t    disp_h;
    uint8_t     chroma_idc;
    uint8_t     bit_depth;

    PoolSlot    pool[QR_SURFACE_POOL_SIZE];
    uint32_t    next_slot;

    // Optional VeBox / SFC fixed-function HQ scaling (1680x1050 -> 1920x1200 XRGB8888)
    bool        use_vpp;
    bool        async_submit;
    bool        export_fence;
    void (*service)(void *);
    void *service_ctx;
    bool        need_idr;
    uint32_t    pool_generation;
    uint32_t    vpp_w;
    uint32_t    vpp_h;
    uint32_t    vpp_active_w;
    uint32_t    vpp_active_h;
    uint8_t     shadow_boost; // 0=OFF, 1=Dark Detail (+12 br / 1.22x contrast), 2=Strong (+22 br / 1.35x contrast)
    uint8_t     cb_level;     // Cached level currently baked into cb_buf
    VABufferID  cb_buf;       // Cached VAProcFilterParameterBufferColorBalance
    VAConfigID  vpp_cfg;
    VAContextID vpp_ctx;
    PoolSlot    vpp_pool[QR_SURFACE_POOL_SIZE];

    HevcSps     sps;
    HevcPps     pps;

    // POC state
    int32_t     prev_tid0_poc_lsb;
    int32_t     prev_tid0_poc_msb;
};

static void destroy_pool_slot(VADisplay dpy, PoolSlot *s) {
    if (s->dmabuf_fd >= 0) {
        close(s->dmabuf_fd);
        s->dmabuf_fd = -1;
    }
    if (s->surface != VA_INVALID_SURFACE) {
        vaDestroySurfaces(dpy, &s->surface, 1);
        s->surface = VA_INVALID_SURFACE;
    }
    s->in_dpb = false;
}

static bool export_slot_dmabuf(VADisplay dpy, PoolSlot *slot, uint32_t expected_drm_fmt) {
    VADRMPRIMESurfaceDescriptor desc;
    memset(&desc, 0, sizeof(desc));
    VAStatus st = vaExportSurfaceHandle(
        dpy,
        slot->surface,
        VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
        VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
        &desc
    );
    if (st != VA_STATUS_SUCCESS || desc.num_objects == 0 || desc.num_layers == 0) {
        fprintf(stderr, "[vaapi] vaExportSurfaceHandle failed: %s\n", vaErrorStr(st));
        return false;
    }
    // Both presenters import exactly one object and one composed layer.
    if (desc.num_objects != 1 || desc.num_layers != 1 ||
        !desc.layers[0].num_planes || desc.layers[0].num_planes > 4) {
        for (unsigned i = 0; i < desc.num_objects; ++i) close(desc.objects[i].fd);
        return false;
    }
    // Single-object multi-plane (standard on Intel iHD)
    slot->dmabuf_fd    = desc.objects[0].fd;
    for (uint32_t i = 1; i < desc.num_objects; i++) close(desc.objects[i].fd);
    slot->drm_format   = expected_drm_fmt ? expected_drm_fmt : desc.layers[0].drm_format;
    slot->drm_modifier = desc.objects[0].drm_format_modifier;
    slot->num_planes   = desc.layers[0].num_planes;
    for (uint32_t p = 0; p < slot->num_planes && p < 4; p++) {
        slot->offset[p] = desc.layers[0].offset[p];
        slot->pitch[p]  = desc.layers[0].pitch[p];
    }
    return true;
}

static void destroy_contexts(QrVaHevcDecoder *dec) {
    // Ensure any in-flight async VDBox/VeBox jobs complete before tearing down surfaces
    for (int i = 0; i < QR_SURFACE_POOL_SIZE; i++) {
        if (dec->vpp_pool[i].surface != VA_INVALID_SURFACE) (void)vaSyncSurface(dec->va_dpy, dec->vpp_pool[i].surface);
        if (dec->pool[i].surface != VA_INVALID_SURFACE)     (void)vaSyncSurface(dec->va_dpy, dec->pool[i].surface);
    }
    if (dec->cb_buf != VA_INVALID_ID)  { vaDestroyBuffer(dec->va_dpy, dec->cb_buf);   dec->cb_buf = VA_INVALID_ID; dec->cb_level = 0; }
    if (dec->vpp_ctx != VA_INVALID_ID) { vaDestroyContext(dec->va_dpy, dec->vpp_ctx); dec->vpp_ctx = VA_INVALID_ID; }
    if (dec->vpp_cfg != VA_INVALID_ID) { vaDestroyConfig(dec->va_dpy, dec->vpp_cfg);  dec->vpp_cfg = VA_INVALID_ID; }
    if (dec->dec_ctx != VA_INVALID_ID) { vaDestroyContext(dec->va_dpy, dec->dec_ctx); dec->dec_ctx = VA_INVALID_ID; }
    if (dec->dec_cfg != VA_INVALID_ID) { vaDestroyConfig(dec->va_dpy, dec->dec_cfg);  dec->dec_cfg = VA_INVALID_ID; }
    for (int i = 0; i < QR_SURFACE_POOL_SIZE; i++) {
        destroy_pool_slot(dec->va_dpy, &dec->pool[i]);
        destroy_pool_slot(dec->va_dpy, &dec->vpp_pool[i]);
    }
}

static bool ensure_vpp_context(QrVaHevcDecoder *dec) {
    if (dec->vpp_ctx != VA_INVALID_ID) return true;
    uint32_t out_w = (dec->use_vpp && dec->vpp_w > 0) ? dec->vpp_w : dec->disp_w;
    uint32_t out_h = (dec->use_vpp && dec->vpp_h > 0) ? dec->vpp_h : dec->disp_h;
    if (out_w == 0 || out_h == 0) return false;

    VAConfigAttrib vpp_attrs[1];
    int vpp_num_attrs = 0;
    VAConfigAttrib prio_attr = { .type = VAConfigAttribContextPriority, .value = VA_ATTRIB_NOT_SUPPORTED };
    if (vaGetConfigAttributes(dec->va_dpy, VAProfileNone, VAEntrypointVideoProc, &prio_attr, 1) == VA_STATUS_SUCCESS &&
        prio_attr.value != VA_ATTRIB_NOT_SUPPORTED) {
        VAConfigAttribValContextPriority pval = { .value = prio_attr.value };
        if (pval.bits.priority > 0) {
            vpp_attrs[vpp_num_attrs++] = prio_attr; // Request max VeBox GPU priority
        }
    }
    VAStatus st = vaCreateConfig(dec->va_dpy, VAProfileNone, VAEntrypointVideoProc,
                                 vpp_num_attrs > 0 ? vpp_attrs : NULL, vpp_num_attrs, &dec->vpp_cfg);
    if (st != VA_STATUS_SUCCESS && vpp_num_attrs > 0) {
        st = vaCreateConfig(dec->va_dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &dec->vpp_cfg);
    }
    if (st != VA_STATUS_SUCCESS) return false;

    VASurfaceAttrib v_attr;
    memset(&v_attr, 0, sizeof(v_attr));
    v_attr.type          = VASurfaceAttribPixelFormat;
    v_attr.flags         = VA_SURFACE_ATTRIB_SETTABLE;
    v_attr.value.type    = VAGenericValueTypeInteger;
    v_attr.value.value.i = (int32_t)VA_FOURCC_BGRX;

    VASurfaceID vsurfs[QR_SURFACE_POOL_SIZE];
    st = vaCreateSurfaces(dec->va_dpy, VA_RT_FORMAT_RGB32, out_w, out_h, vsurfs, QR_SURFACE_POOL_SIZE, &v_attr, 1);
    if (st != VA_STATUS_SUCCESS) {
        vaDestroyConfig(dec->va_dpy, dec->vpp_cfg);
        dec->vpp_cfg = VA_INVALID_ID;
        return false;
    }
    bool exported = true;
    for (int i = 0; i < QR_SURFACE_POOL_SIZE; i++) {
        dec->vpp_pool[i].surface = vsurfs[i];
        if (!export_slot_dmabuf(dec->va_dpy, &dec->vpp_pool[i], DRM_FORMAT_XRGB8888)) exported = false;
    }
    if (!exported || vaCreateContext(dec->va_dpy, dec->vpp_cfg, (int)out_w, (int)out_h, VA_PROGRESSIVE, vsurfs, QR_SURFACE_POOL_SIZE, &dec->vpp_ctx) != VA_STATUS_SUCCESS) {
        for (int i = 0; i < QR_SURFACE_POOL_SIZE; i++) destroy_pool_slot(dec->va_dpy, &dec->vpp_pool[i]);
        vaDestroyConfig(dec->va_dpy, dec->vpp_cfg);
        dec->vpp_cfg = VA_INVALID_ID;
        dec->vpp_ctx = VA_INVALID_ID;
        return false;
    }
    dec->vpp_active_w = out_w;
    dec->vpp_active_h = out_h;
    return true;
}

static bool configure_from_sps(QrVaHevcDecoder *dec, const HevcSps *sps) {
    uint32_t cw = sps->pic_width_in_luma_samples;
    uint32_t ch = sps->pic_height_in_luma_samples;
    uint32_t dw = cw - sps->crop_left - sps->crop_right;
    uint32_t dh = ch - sps->crop_top - sps->crop_bottom;
    uint8_t  bd = 8 + sps->bit_depth_luma_minus8;

    if (dec->dec_ctx != VA_INVALID_ID &&
        dec->coded_w == cw && dec->coded_h == ch && dec->disp_w == dw && dec->disp_h == dh &&
        dec->chroma_idc == sps->chroma_format_idc && dec->bit_depth == bd) {
        return true;
    }

    destroy_contexts(dec);
    dec->pool_generation++;
    dec->need_idr = true;

    VAProfile profile;
    unsigned int rt_fmt;
    uint32_t va_fourcc;
    uint32_t drm_fmt;

    if (sps->chroma_format_idc == 3) {
        dec->is_rext = true;
        if (bd > 8) {
            profile   = VAProfileHEVCMain444_10;
            rt_fmt    = VA_RT_FORMAT_YUV444_10;
            va_fourcc = VA_FOURCC_Y410;
            drm_fmt   = DRM_FORMAT_Y410;
        } else {
            profile   = VAProfileHEVCMain444;
            rt_fmt    = VA_RT_FORMAT_YUV444;
            va_fourcc = VA_FOURCC_XYUV;
            drm_fmt   = DRM_FORMAT_XYUV8888;
        }
    } else {
        dec->is_rext = false;
        if (bd > 8) {
            profile   = VAProfileHEVCMain10;
            rt_fmt    = VA_RT_FORMAT_YUV420_10;
            va_fourcc = VA_FOURCC_P010;
            drm_fmt   = DRM_FORMAT_P010;
        } else {
            profile   = VAProfileHEVCMain;
            rt_fmt    = VA_RT_FORMAT_YUV420;
            va_fourcc = VA_FOURCC_NV12;
            drm_fmt   = DRM_FORMAT_NV12;
        }
    }

    VAConfigAttrib cfg_attrs[2];
    int num_cfg_attrs = 0;
    cfg_attrs[num_cfg_attrs++] = (VAConfigAttrib){ .type = VAConfigAttribRTFormat, .value = rt_fmt };
    VAConfigAttrib dec_prio = { .type = VAConfigAttribContextPriority, .value = VA_ATTRIB_NOT_SUPPORTED };
    if (vaGetConfigAttributes(dec->va_dpy, profile, VAEntrypointVLD, &dec_prio, 1) == VA_STATUS_SUCCESS &&
        dec_prio.value != VA_ATTRIB_NOT_SUPPORTED) {
        VAConfigAttribValContextPriority pval = { .value = dec_prio.value };
        if (pval.bits.priority > 0) {
            cfg_attrs[num_cfg_attrs++] = dec_prio; // Request max VDBox GPU priority under >90% load
        }
    }
    VAStatus st = vaCreateConfig(dec->va_dpy, profile, VAEntrypointVLD, cfg_attrs, num_cfg_attrs, &dec->dec_cfg);
    if (st != VA_STATUS_SUCCESS && num_cfg_attrs > 1) {
        st = vaCreateConfig(dec->va_dpy, profile, VAEntrypointVLD, cfg_attrs, 1, &dec->dec_cfg);
    }
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaCreateConfig(profile=%d) failed: %s\n", (int)profile, vaErrorStr(st));
        return false;
    }

    VASurfaceAttrib s_attr;
    memset(&s_attr, 0, sizeof(s_attr));
    s_attr.type        = VASurfaceAttribPixelFormat;
    s_attr.flags       = VA_SURFACE_ATTRIB_SETTABLE;
    s_attr.value.type  = VAGenericValueTypeInteger;
    s_attr.value.value.i = (int32_t)va_fourcc;

    VASurfaceID surfs[QR_SURFACE_POOL_SIZE];
    st = vaCreateSurfaces(dec->va_dpy, rt_fmt, cw, ch, surfs, QR_SURFACE_POOL_SIZE, &s_attr, 1);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaCreateSurfaces(%ux%u) failed: %s\n", cw, ch, vaErrorStr(st));
        return false;
    }

    for (int i = 0; i < QR_SURFACE_POOL_SIZE; i++) {
        dec->pool[i].surface = surfs[i];
        dec->pool[i].in_dpb  = false;
        if (!export_slot_dmabuf(dec->va_dpy, &dec->pool[i], drm_fmt)) {
            destroy_contexts(dec);
            return false;
        }
    }

    st = vaCreateContext(dec->va_dpy, dec->dec_cfg, (int)cw, (int)ch, VA_PROGRESSIVE, surfs, QR_SURFACE_POOL_SIZE, &dec->dec_ctx);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaCreateContext failed: %s\n", vaErrorStr(st));
        destroy_contexts(dec);
        return false;
    }

    dec->coded_w    = cw;
    dec->coded_h    = ch;
    dec->disp_w     = dw;
    dec->disp_h     = dh;
    dec->chroma_idc = sps->chroma_format_idc;
    dec->bit_depth  = bd;
    dec->next_slot  = 0;

    // Optional VeBox / SFC HQ scaler or Shadow Boost hardware Procamp
    if (dec->use_vpp || dec->shadow_boost > 0) {
        (void)ensure_vpp_context(dec);
    }

    fprintf(stderr, "[vaapi] Configured HW decoder: %ux%u (coded %ux%u) chroma=%u depth=%u vpp=%d shadow_boost=%u\n",
            dw, dh, cw, ch, sps->chroma_format_idc, bd, (int)dec->use_vpp, (unsigned)dec->shadow_boost);
    return true;
}

QrVaHevcDecoder *qr_dec_create(bool use_vpp_hq_scale, uint32_t vpp_out_w, uint32_t vpp_out_h) {
    QrVaHevcDecoder *dec = (QrVaHevcDecoder *)calloc(1, sizeof(QrVaHevcDecoder));
    if (!dec) return NULL;
    dec->drm_fd  = -1;
    dec->dec_cfg = VA_INVALID_ID;
    dec->dec_ctx = VA_INVALID_ID;
    dec->vpp_cfg = VA_INVALID_ID;
    dec->vpp_ctx = VA_INVALID_ID;
    dec->cb_buf  = VA_INVALID_ID;
    dec->use_vpp = use_vpp_hq_scale;
    dec->vpp_w   = vpp_out_w;
    dec->vpp_h   = vpp_out_h;
    for (int i = 0; i < QR_SURFACE_POOL_SIZE; i++) {
        dec->pool[i].surface     = VA_INVALID_SURFACE;
        dec->pool[i].dmabuf_fd   = -1;
        dec->vpp_pool[i].surface   = VA_INVALID_SURFACE;
        dec->vpp_pool[i].dmabuf_fd = -1;
    }

    dec->drm_fd = open("/dev/dri/renderD128", O_RDWR);
    if (dec->drm_fd < 0) { free(dec); return NULL; }
    dec->va_dpy = vaGetDisplayDRM(dec->drm_fd);
    if (!dec->va_dpy) { close(dec->drm_fd); free(dec); return NULL; }

    int maj = 0, min = 0;
    if (vaInitialize(dec->va_dpy, &maj, &min) != VA_STATUS_SUCCESS) {
        close(dec->drm_fd);
        free(dec);
        return NULL;
    }
    return dec;
}

void qr_dec_destroy(QrVaHevcDecoder *dec) {
    if (!dec) return;
    destroy_contexts(dec);
    if (dec->va_dpy) vaTerminate(dec->va_dpy);
    if (dec->drm_fd >= 0) close(dec->drm_fd);
    free(dec);
}

void qr_dec_set_service(QrVaHevcDecoder *dec, void (*service)(void *), void *ctx) {
    dec->service = service;
    dec->service_ctx = ctx;
}

void qr_dec_set_async(QrVaHevcDecoder *dec, bool enable) {
    if (dec) dec->async_submit = enable;
}

void qr_dec_set_fence_export(QrVaHevcDecoder *dec, bool enable) {
    if (dec) dec->export_fence = enable;
}

void qr_dec_set_shadow_boost(QrVaHevcDecoder *dec, uint8_t level) {
    if (!dec) return;
    dec->shadow_boost = (level > 2) ? 2 : level;
    if (dec->cb_buf != VA_INVALID_ID) {
        vaDestroyBuffer(dec->va_dpy, dec->cb_buf);
        dec->cb_buf = VA_INVALID_ID;
        dec->cb_level = 0;
    }
    fprintf(stderr, "[vaapi] Hardware Shadow Boost / High-Contrast -> level %u (%s)\n",
            (unsigned)dec->shadow_boost,
            dec->shadow_boost == 0 ? "OFF" : (dec->shadow_boost == 1 ? "Dark Detail" : "Strong Dark Boost"));
}

uint8_t qr_dec_get_shadow_boost(const QrVaHevcDecoder *dec) {
    return dec ? dec->shadow_boost : 0;
}

int qr_dec_get_drm_fd(const QrVaHevcDecoder *dec) {
    return dec ? dec->drm_fd : -1;
}

uint32_t qr_dec_pool_size(const QrVaHevcDecoder *dec) {
    (void)dec;
    return QR_SURFACE_POOL_SIZE;
}

// ---------------------------------------------------------------------------
// Slice Header Parser & Picture Decode Submission
// ---------------------------------------------------------------------------

typedef struct {
    const uint8_t *nal;
    uint32_t       len;
    uint8_t        nal_type;
    uint8_t        tid;
} NalUnit;

#ifdef __AVX2__
#include <immintrin.h>
#endif

// Find the terminating 01 byte. Check the two preceding bytes across vector
// boundaries, so even a split prefix needs no overlap or padded input.
static uint32_t next_prefix(const uint8_t *data, uint32_t i, uint32_t len) {
#ifdef __AVX2__
    while (i < len && len - i >= 32) {
        __m256i bytes = _mm256_loadu_si256((const __m256i *)(data + i));
        unsigned mask = (unsigned)_mm256_movemask_epi8(_mm256_cmpeq_epi8(bytes, _mm256_set1_epi8(1)));
        while (mask) {
            uint32_t j = i + __builtin_ctz(mask);
            if (!(data[j-2] | data[j-1])) return j;
            mask &= mask - 1;
        }
        i += 32;
    }
#endif
    for (; i < len; i++)
        if (data[i] == 1 && !(data[i-2] | data[i-1])) return i;
    return len;
}

static uint32_t split_annexb(const uint8_t *data, uint32_t len, NalUnit *out, uint32_t max_nals) {
    uint32_t count = 0;
    uint32_t prefix = next_prefix(data, 2, len);
    while (prefix < len && count < max_nals) {
        uint32_t start = prefix + 1;
        prefix = len - start >= 3 ? next_prefix(data, start + 2, len) : len;
        uint32_t end = prefix == len ? len : prefix - 2;
        if (prefix != len && end > start && data[end-1] == 0) end--;
        if (end - start > 2) {
            out[count].nal = data + start;
            out[count].len = end - start;
            out[count].nal_type = (data[start] >> 1) & 0x3F;
            out[count].tid = data[start + 1] & 0x07;
            count++;
        }
    }
    return count;
}

static uint32_t ceil_log2(uint32_t v) {
    uint32_t r = 0;
    if (v <= 1) return 0;
    v -= 1;
    while (v > 0) { v >>= 1; r++; }
    return r;
}

static int find_dpb_by_poc(const QrVaHevcDecoder *dec, int32_t poc) {
    for (int i = 0; i < QR_SURFACE_POOL_SIZE; i++) {
        if (dec->pool[i].in_dpb && dec->pool[i].poc == poc) return i;
    }
    return -1;
}

static bool parse_slice_header_and_fill(
    QrVaHevcDecoder *dec,
    const NalUnit   *nu,
    bool             is_first_slice_of_pic,
    bool             is_last_slice_of_pic,
    int32_t         *io_poc,
    HevcStRps       *out_active_rps,
    uint32_t        *out_st_rps_bits,
    uint8_t          ref_pic_list0[15],
    uint8_t         *out_num_l0_active,
    VASliceParameterBufferHEVCExtension *sp_ext
) {
    const HevcSps *sps = &dec->sps;
    const HevcPps *pps = &dec->pps;
    BitReader br;
    br_init(&br, nu->nal + 2, nu->len - 2);
    memset(sp_ext, 0, sizeof(*sp_ext));

    VASliceParameterBufferHEVC *sp = &sp_ext->base;
    sp->slice_data_size   = nu->len;
    sp->slice_data_offset = 0;
    sp->slice_data_flag   = VA_SLICE_DATA_FLAG_ALL;
    for (int l = 0; l < 2; l++)
        for (int r = 0; r < 15; r++)
            sp->RefPicList[l][r] = 0xFF;
    sp->collocated_ref_idx = 0xFF;

    uint32_t first_slice = br_read_u1(&br);
    if ((first_slice != 0) != is_first_slice_of_pic) return false;
    bool is_irap = (nu->nal_type >= 16 && nu->nal_type <= 23);
    bool is_idr  = (nu->nal_type == 19 || nu->nal_type == 20);
    if (is_irap) (void)br_read_u1(&br); // no_output_of_prior_pics_flag

    (void)br_read_ue(&br); // slice_pic_parameter_set_id

    uint32_t dependent_slice = 0;
    if (!first_slice) {
        if (pps->dependent_slice_segments_enabled_flag) dependent_slice = br_read_u1(&br);
        uint32_t log2_ctb = (uint32_t)sps->log2_min_luma_coding_block_size_minus3 + 3 + sps->log2_diff_max_min_luma_coding_block_size;
        uint32_t ctb_sz   = 1u << log2_ctb;
        uint32_t pic_w_ctbs = (sps->pic_width_in_luma_samples + ctb_sz - 1) / ctb_sz;
        uint32_t pic_h_ctbs = (sps->pic_height_in_luma_samples + ctb_sz - 1) / ctb_sz;
        uint32_t addr_bits  = ceil_log2(pic_w_ctbs * pic_h_ctbs);
        sp->slice_segment_address = br_read_bits(&br, addr_bits);
    }

    uint32_t slice_type = 2; // I-slice default
    uint32_t st_rps_bits = 0;
    HevcStRps cur_rps;
    memset(&cur_rps, 0, sizeof(cur_rps));
    int32_t cur_poc = *io_poc;

    if (!dependent_slice) {
        for (uint32_t i = 0; i < pps->num_extra_slice_header_bits; i++) (void)br_read_u1(&br);
        slice_type = br_read_ue(&br);
        if (pps->output_flag_present_flag) (void)br_read_u1(&br);
        if (sps->separate_colour_plane_flag) sp->LongSliceFlags.fields.color_plane_id = br_read_bits(&br, 2);

        if (is_idr) {
            cur_poc = 0;
            if (is_first_slice_of_pic) {
                dec->prev_tid0_poc_lsb = 0;
                dec->prev_tid0_poc_msb = 0;
            }
        } else {
            uint32_t poc_bits = (uint32_t)sps->log2_max_pic_order_cnt_lsb_minus4 + 4;
            int32_t max_poc_lsb = 1 << poc_bits;
            int32_t poc_lsb = (int32_t)br_read_bits(&br, poc_bits);

            int32_t poc_msb;
            if ((poc_lsb < dec->prev_tid0_poc_lsb) && ((dec->prev_tid0_poc_lsb - poc_lsb) >= (max_poc_lsb / 2))) {
                poc_msb = dec->prev_tid0_poc_msb + max_poc_lsb;
            } else if ((poc_lsb > dec->prev_tid0_poc_lsb) && ((poc_lsb - dec->prev_tid0_poc_lsb) > (max_poc_lsb / 2))) {
                poc_msb = dec->prev_tid0_poc_msb - max_poc_lsb;
            } else {
                poc_msb = dec->prev_tid0_poc_msb;
            }
            cur_poc = poc_msb + poc_lsb;
            if (is_first_slice_of_pic && nu->tid == 1) { // temporal_id == 0 (tid = temporal_id + 1)
                dec->prev_tid0_poc_lsb = poc_lsb;
                dec->prev_tid0_poc_msb = poc_msb;
            }

            uint32_t rps_from_sps = br_read_u1(&br);
            if (!rps_from_sps) {
                uint32_t b0 = br_bits_consumed(&br);
                parse_st_ref_pic_set(&br, sps->num_short_term_ref_pic_sets, sps->num_short_term_ref_pic_sets, sps->st_rps, &cur_rps);
                st_rps_bits = br_bits_consumed(&br) - b0;
            } else if (sps->num_short_term_ref_pic_sets > 1) {
                uint32_t rps_idx = br_read_bits(&br, ceil_log2(sps->num_short_term_ref_pic_sets));
                cur_rps = sps->st_rps[rps_idx];
            } else if (sps->num_short_term_ref_pic_sets == 1) {
                cur_rps = sps->st_rps[0];
            }

            if (sps->long_term_ref_pics_present_flag) {
                uint32_t num_lt_sps = (sps->num_long_term_ref_pics_sps > 0) ? br_read_ue(&br) : 0;
                uint32_t num_lt_pics = br_read_ue(&br);
                for (uint32_t i = 0; i < num_lt_sps + num_lt_pics; i++) {
                    if (i < num_lt_sps) {
                        if (sps->num_long_term_ref_pics_sps > 1)
                            (void)br_read_bits(&br, ceil_log2(sps->num_long_term_ref_pics_sps));
                    } else {
                        (void)br_read_bits(&br, poc_bits);
                        (void)br_read_u1(&br);
                    }
                    if (br_read_u1(&br)) (void)br_read_ue(&br);
                }
            }

            if (sps->sps_temporal_mvp_enabled_flag) {
                sp->LongSliceFlags.fields.slice_temporal_mvp_enabled_flag = br_read_u1(&br);
            }
        }

        if (sps->sample_adaptive_offset_enabled_flag) {
            sp->LongSliceFlags.fields.slice_sao_luma_flag = br_read_u1(&br);
            if (sps->chroma_format_idc != 0) {
                sp->LongSliceFlags.fields.slice_sao_chroma_flag = br_read_u1(&br);
            }
        }

        uint8_t num_l0 = pps->num_ref_idx_l0_default_active_minus1;
        uint8_t num_l1 = pps->num_ref_idx_l1_default_active_minus1;
        if (slice_type == 1 || slice_type == 0) { // P or B
            if (br_read_u1(&br)) { // num_ref_idx_active_override_flag
                num_l0 = (uint8_t)br_read_ue(&br);
                if (slice_type == 0) num_l1 = (uint8_t)br_read_ue(&br);
            }
            sp->num_ref_idx_l0_active_minus1 = num_l0;
            sp->num_ref_idx_l1_active_minus1 = num_l1;

            // Default RefPicList0 from RPS
            for (uint32_t i = 0; i <= num_l0 && i < 15; i++) {
                sp->RefPicList[0][i] = ref_pic_list0[i];
            }

            if (pps->lists_modification_present_flag) {
                uint32_t n_curr = cur_rps.num_neg + cur_rps.num_pos;
                if (n_curr > 1) {
                    if (br_read_u1(&br)) {
                        uint32_t bits = ceil_log2(n_curr);
                        for (uint32_t i = 0; i <= num_l0; i++) {
                            uint32_t idx = br_read_bits(&br, bits);
                            if (i < 15 && idx < 15) sp->RefPicList[0][i] = ref_pic_list0[idx];
                        }
                    }
                    if (slice_type == 0 && br_read_u1(&br)) {
                        uint32_t bits = ceil_log2(n_curr);
                        for (uint32_t i = 0; i <= num_l1; i++) (void)br_read_bits(&br, bits);
                    }
                }
            }
            if (slice_type == 0) sp->LongSliceFlags.fields.mvd_l1_zero_flag = br_read_u1(&br);
            if (pps->cabac_init_present_flag) sp->LongSliceFlags.fields.cabac_init_flag = br_read_u1(&br);
            if (sp->LongSliceFlags.fields.slice_temporal_mvp_enabled_flag) {
                uint32_t coll_from_l0 = (slice_type == 0) ? br_read_u1(&br) : 1;
                sp->LongSliceFlags.fields.collocated_from_l0_flag = coll_from_l0;
                if ((coll_from_l0 && num_l0 > 0) || (!coll_from_l0 && num_l1 > 0)) {
                    sp->collocated_ref_idx = (uint8_t)br_read_ue(&br);
                } else {
                    sp->collocated_ref_idx = 0;
                }
            }
            if ((pps->weighted_pred_flag && slice_type == 1) || (pps->weighted_bipred_flag && slice_type == 0)) {
                // Skip pred_weight_table if ever enabled
                uint32_t luma_w_denom = br_read_ue(&br);
                sp->luma_log2_weight_denom = (uint8_t)luma_w_denom;
                if (sps->chroma_format_idc != 0) sp->delta_chroma_log2_weight_denom = (int8_t)br_read_se(&br);
                uint8_t lwf[15] = {0}, cwf[15] = {0};
                for (uint32_t i = 0; i <= num_l0 && i < 15; i++) lwf[i] = (uint8_t)br_read_u1(&br);
                if (sps->chroma_format_idc != 0)
                    for (uint32_t i = 0; i <= num_l0 && i < 15; i++) cwf[i] = (uint8_t)br_read_u1(&br);
                for (uint32_t i = 0; i <= num_l0 && i < 15; i++) {
                    if (lwf[i]) { sp->delta_luma_weight_l0[i] = (int8_t)br_read_se(&br); sp->luma_offset_l0[i] = (int8_t)br_read_se(&br); }
                    if (cwf[i]) {
                        for (int c = 0; c < 2; c++) {
                            sp->delta_chroma_weight_l0[i][c] = (int8_t)br_read_se(&br);
                            sp->ChromaOffsetL0[i][c] = (int8_t)br_read_se(&br);
                        }
                    }
                }
            }
            sp->five_minus_max_num_merge_cand = (uint8_t)br_read_ue(&br);
        }

        sp->slice_qp_delta = (int8_t)br_read_se(&br);
        if (pps->pps_slice_chroma_qp_offsets_present_flag) {
            sp->slice_cb_qp_offset = (int8_t)br_read_se(&br);
            sp->slice_cr_qp_offset = (int8_t)br_read_se(&br);
        }
        if (pps->chroma_qp_offset_list_enabled_flag) {
            sp_ext->rext.slice_ext_flags.bits.cu_chroma_qp_offset_enabled_flag = br_read_u1(&br);
        }

        uint8_t deblock_disabled = pps->pps_deblocking_filter_disabled_flag;
        sp->slice_beta_offset_div2 = pps->pps_beta_offset_div2;
        sp->slice_tc_offset_div2   = pps->pps_tc_offset_div2;
        if (pps->deblocking_filter_override_enabled_flag && br_read_u1(&br)) {
            deblock_disabled = (uint8_t)br_read_u1(&br);
            if (!deblock_disabled) {
                sp->slice_beta_offset_div2 = (int8_t)br_read_se(&br);
                sp->slice_tc_offset_div2   = (int8_t)br_read_se(&br);
            }
        }
        sp->LongSliceFlags.fields.slice_deblocking_filter_disabled_flag = deblock_disabled;

        if (pps->pps_loop_filter_across_slices_enabled_flag &&
            (sp->LongSliceFlags.fields.slice_sao_luma_flag ||
             sp->LongSliceFlags.fields.slice_sao_chroma_flag || !deblock_disabled)) {
            sp->LongSliceFlags.fields.slice_loop_filter_across_slices_enabled_flag = br_read_u1(&br);
        } else {
            sp->LongSliceFlags.fields.slice_loop_filter_across_slices_enabled_flag =
                pps->pps_loop_filter_across_slices_enabled_flag;
        }
        *out_num_l0_active = num_l0;
    }

    if (pps->tiles_enabled_flag || pps->entropy_coding_sync_enabled_flag) {
        uint32_t num_ep = br_read_ue(&br);
        sp->num_entry_point_offsets = (uint16_t)num_ep;
        if (num_ep > 0) {
            uint32_t off_len = br_read_ue(&br) + 1;
            for (uint32_t i = 0; i < num_ep; i++) (void)br_read_bits(&br, off_len);
        }
    }
    if (pps->slice_segment_header_extension_present_flag) {
        uint32_t ext_len = br_read_ue(&br);
        for (uint32_t i = 0; i < ext_len; i++) (void)br_read_bits(&br, 8);
    }

    br_byte_align(&br);

    sp->LongSliceFlags.fields.LastSliceOfPic               = is_last_slice_of_pic ? 1 : 0;
    sp->LongSliceFlags.fields.dependent_slice_segment_flag = dependent_slice;
    sp->LongSliceFlags.fields.slice_type                   = slice_type;
    // VA-API expects byte offset from NAL header to slice_data() in RBSP coordinates
    sp->slice_data_byte_offset         = 2u + br.rbsp_bytes_read;
    sp->slice_data_num_emu_prevn_bytes = (uint16_t)br.emu_prev_count;

    if (br.eof || sp->slice_data_byte_offset + br.emu_prev_count >= nu->len) return false;
    *io_poc = cur_poc;
    if (is_first_slice_of_pic) {
        *out_active_rps  = cur_rps;
        *out_st_rps_bits = st_rps_bits;
    }
    return true;
}

bool qr_dec_decode_frame(
    QrVaHevcDecoder *dec,
    const uint8_t   *annexb_data,
    uint32_t         annexb_len,
    uint32_t         compositor_slots,
    QrDecodedFrame  *out_frame
) {
    if (!dec || !annexb_data || !out_frame || annexb_len < 6) return false;
    const bool recovering = dec->need_idr;
    const uint32_t old_generation = dec->pool_generation;
    // Every error exit invalidates the prediction chain until a clean IDR.
    dec->need_idr = true;
    uint64_t t0 = mono_now_us();

    NalUnit nals[33];
    uint32_t n_nals = split_annexb(annexb_data, annexb_len, nals, 33);
    if (n_nals > 32) return false;

    NalUnit slices[QR_MAX_SLICES];
    uint32_t n_slices = 0;

    for (uint32_t i = 0; i < n_nals; i++) {
        uint8_t nt = nals[i].nal_type;
        if (nt == 33) {
            if (!parse_sps(nals[i].nal, nals[i].len, &dec->sps)) return false;
            const uint32_t prev_gen = dec->pool_generation;
            if (!configure_from_sps(dec, &dec->sps)) return false;
            // Exclude one-time VA surface/DMA-BUF pool allocation from per-frame decode latency
            if (dec->pool_generation != prev_gen) t0 = mono_now_us();
        } else if (nt == 34) {
            if (!parse_pps(nals[i].nal, nals[i].len, &dec->pps)) return false;
        } else if (nt <= 21) {
            if (n_slices == QR_MAX_SLICES) return false;
            slices[n_slices++] = nals[i];
        }
    }

    if (n_slices == 0 || !dec->sps.valid || !dec->pps.valid || dec->dec_ctx == VA_INVALID_ID) {
        return false;
    }

    bool is_idr = (slices[0].nal_type == 19 || slices[0].nal_type == 20);
    if ((recovering || old_generation != dec->pool_generation) && !is_idr) return false;
    if (is_idr) {
        for (int i = 0; i < QR_SURFACE_POOL_SIZE; i++) dec->pool[i].in_dpb = false;
    }

    // Pick next surface slot that is NOT currently held as a DPB reference
    uint32_t slot_idx = QR_SURFACE_POOL_SIZE;
    for (uint32_t tries = 0; tries < QR_SURFACE_POOL_SIZE; tries++) {
        uint32_t cand = (dec->next_slot + tries) % QR_SURFACE_POOL_SIZE;
        if (!dec->pool[cand].in_dpb && !(compositor_slots & (1u << cand))) {
            slot_idx = cand;
            break;
        }
    }
    if (slot_idx == QR_SURFACE_POOL_SIZE) return false;
    dec->next_slot = (slot_idx + 1) % QR_SURFACE_POOL_SIZE;
    PoolSlot *curr_slot = &dec->pool[slot_idx];

    bool is_rap = (slices[0].nal_type >= 16 && slices[0].nal_type <= 21);

    // Pre-pass slice 0 to compute POC and RPS so we can populate ReferenceFrames[] & RefPicList0[]
    int32_t cur_poc = 0;
    HevcStRps active_rps;
    memset(&active_rps, 0, sizeof(active_rps));
    uint32_t st_rps_bits = 0;
    uint8_t identity_l0[15];
    for (uint8_t i = 0; i < 15; i++) identity_l0[i] = i;
    uint8_t num_l0_active = 0;
    VASliceParameterBufferHEVCExtension slice_params[QR_MAX_SLICES];

    // Save POC state so if this P-frame is unreferenceable (missing ref), we don't corrupt decoder state
    int32_t saved_poc_lsb = dec->prev_tid0_poc_lsb;
    int32_t saved_poc_msb = dec->prev_tid0_poc_msb;

    // First pass: extract POC & RPS
    if (!parse_slice_header_and_fill(dec, &slices[0], true, n_slices == 1, &cur_poc, &active_rps, &st_rps_bits, identity_l0, &num_l0_active, &slice_params[0])) {
        dec->prev_tid0_poc_lsb = saved_poc_lsb;
        dec->prev_tid0_poc_msb = saved_poc_msb;
        return false;
    }

    // Build VAPictureParameterBufferHEVCExtension
    VAPictureParameterBufferHEVCExtension pp_ext;
    memset(&pp_ext, 0, sizeof(pp_ext));
    VAPictureParameterBufferHEVC *pp = &pp_ext.base;

    pp->CurrPic.picture_id = curr_slot->surface;
    pp->CurrPic.pic_order_cnt = cur_poc;
    pp->CurrPic.flags = 0;

    for (int i = 0; i < 15; i++) {
        pp->ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
        pp->ReferenceFrames[i].flags      = VA_PICTURE_HEVC_INVALID;
    }

    // Populate ReferenceFrames[] from active RPS and map RefPicList0
    uint8_t ref_count = 0;
    uint8_t ref_list0[15];
    memset(ref_list0, 0xFF, sizeof(ref_list0));
    uint8_t l0_pos = 0;
    bool missing_required_ref = false;

    for (uint8_t i = 0; i < active_rps.num_neg && ref_count < 15; i++) {
        int32_t ref_poc = cur_poc + active_rps.delta_poc_s0[i];
        int dpb_i = find_dpb_by_poc(dec, ref_poc);
        if (dpb_i >= 0) {
            pp->ReferenceFrames[ref_count].picture_id    = dec->pool[dpb_i].surface;
            pp->ReferenceFrames[ref_count].pic_order_cnt = ref_poc;
            pp->ReferenceFrames[ref_count].flags         = active_rps.used_s0[i] ? VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE : 0;
            if (active_rps.used_s0[i] && l0_pos < 15) ref_list0[l0_pos++] = ref_count;
            ref_count++;
        } else if (active_rps.used_s0[i]) {
            missing_required_ref = true;
        }
    }
    for (uint8_t i = 0; i < active_rps.num_pos && ref_count < 15; i++) {
        int32_t ref_poc = cur_poc + active_rps.delta_poc_s1[i];
        int dpb_i = find_dpb_by_poc(dec, ref_poc);
        if (dpb_i >= 0) {
            pp->ReferenceFrames[ref_count].picture_id    = dec->pool[dpb_i].surface;
            pp->ReferenceFrames[ref_count].pic_order_cnt = ref_poc;
            pp->ReferenceFrames[ref_count].flags         = active_rps.used_s1[i] ? VA_PICTURE_HEVC_RPS_ST_CURR_AFTER : 0;
            ref_count++;
        } else if (active_rps.used_s1[i]) {
            missing_required_ref = true;
        }
    }

    // Broken Reference Guard: NEVER feed a P-frame with missing reference into VA-API (prevents block noise!)
    uint32_t st0 = slice_params[0].base.LongSliceFlags.fields.slice_type;
    if (!is_idr && st0 != 2 && (missing_required_ref || l0_pos == 0)) {
        dec->prev_tid0_poc_lsb = saved_poc_lsb;
        dec->prev_tid0_poc_msb = saved_poc_msb;
        return false;
    }

    // Fill remaining L0 slots cyclically per HEVC 8.3.4 if needed
    if (l0_pos > 0) {
        for (uint8_t i = l0_pos; i < 15; i++) ref_list0[i] = ref_list0[i % l0_pos];
    }

    // Slice 0 already contains the parsed list indices, including any
    // list modifications. Resolve them now that the RPS has been mapped.
    for (unsigned i = 0; i < 15; ++i) {
        uint8_t *idx = &slice_params[0].base.RefPicList[0][i];
        if (*idx < 15) *idx = ref_list0[*idx];
    }
    for (uint32_t si = 1; si < n_slices; si++) {
        int32_t poc_tmp = cur_poc;
        HevcStRps rps_tmp = active_rps;
        uint32_t bits_tmp = 0;
        if (!parse_slice_header_and_fill(
            dec, &slices[si], false, si + 1 == n_slices,
            &poc_tmp, &rps_tmp, &bits_tmp, ref_list0, &num_l0_active, &slice_params[si]
        )) {
            dec->prev_tid0_poc_lsb = saved_poc_lsb;
            dec->prev_tid0_poc_msb = saved_poc_msb;
            return false;
        }
    }

    const HevcSps *sps = &dec->sps;
    const HevcPps *pps = &dec->pps;

    pp->pic_width_in_luma_samples  = sps->pic_width_in_luma_samples;
    pp->pic_height_in_luma_samples = sps->pic_height_in_luma_samples;

    pp->pic_fields.bits.chroma_format_idc                          = sps->chroma_format_idc;
    pp->pic_fields.bits.separate_colour_plane_flag                 = sps->separate_colour_plane_flag;
    pp->pic_fields.bits.pcm_enabled_flag                           = sps->pcm_enabled_flag;
    pp->pic_fields.bits.scaling_list_enabled_flag                  = sps->scaling_list_enabled_flag;
    pp->pic_fields.bits.transform_skip_enabled_flag                = pps->transform_skip_enabled_flag;
    pp->pic_fields.bits.amp_enabled_flag                           = sps->amp_enabled_flag;
    pp->pic_fields.bits.strong_intra_smoothing_enabled_flag        = sps->strong_intra_smoothing_enabled_flag;
    pp->pic_fields.bits.sign_data_hiding_enabled_flag              = pps->sign_data_hiding_enabled_flag;
    pp->pic_fields.bits.constrained_intra_pred_flag                = pps->constrained_intra_pred_flag;
    pp->pic_fields.bits.cu_qp_delta_enabled_flag                   = pps->cu_qp_delta_enabled_flag;
    pp->pic_fields.bits.weighted_pred_flag                         = pps->weighted_pred_flag;
    pp->pic_fields.bits.weighted_bipred_flag                       = pps->weighted_bipred_flag;
    pp->pic_fields.bits.transquant_bypass_enabled_flag             = pps->transquant_bypass_enabled_flag;
    pp->pic_fields.bits.tiles_enabled_flag                         = pps->tiles_enabled_flag;
    pp->pic_fields.bits.entropy_coding_sync_enabled_flag           = pps->entropy_coding_sync_enabled_flag;
    pp->pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = pps->pps_loop_filter_across_slices_enabled_flag;
    pp->pic_fields.bits.loop_filter_across_tiles_enabled_flag      = pps->loop_filter_across_tiles_enabled_flag;
    pp->pic_fields.bits.pcm_loop_filter_disabled_flag              = sps->pcm_loop_filter_disabled_flag;
    pp->pic_fields.bits.NoPicReorderingFlag                        = (sps->sps_max_num_reorder_pics == 0) ? 1 : 0;
    pp->pic_fields.bits.NoBiPredFlag                               = 1;

    pp->sps_max_dec_pic_buffering_minus1             = sps->sps_max_dec_pic_buffering_minus1;
    pp->bit_depth_luma_minus8                        = sps->bit_depth_luma_minus8;
    pp->bit_depth_chroma_minus8                      = sps->bit_depth_chroma_minus8;
    pp->pcm_sample_bit_depth_luma_minus1             = sps->pcm_sample_bit_depth_luma_minus1;
    pp->pcm_sample_bit_depth_chroma_minus1           = sps->pcm_sample_bit_depth_chroma_minus1;
    pp->log2_min_luma_coding_block_size_minus3       = sps->log2_min_luma_coding_block_size_minus3;
    pp->log2_diff_max_min_luma_coding_block_size     = sps->log2_diff_max_min_luma_coding_block_size;
    pp->log2_min_transform_block_size_minus2         = sps->log2_min_luma_transform_block_size_minus2;
    pp->log2_diff_max_min_transform_block_size       = sps->log2_diff_max_min_luma_transform_block_size;
    pp->log2_min_pcm_luma_coding_block_size_minus3   = sps->log2_min_pcm_luma_coding_block_size_minus3;
    pp->log2_diff_max_min_pcm_luma_coding_block_size = sps->log2_diff_max_min_pcm_luma_coding_block_size;
    pp->max_transform_hierarchy_depth_intra          = sps->max_transform_hierarchy_depth_intra;
    pp->max_transform_hierarchy_depth_inter          = sps->max_transform_hierarchy_depth_inter;
    pp->init_qp_minus26                              = pps->init_qp_minus26;
    pp->diff_cu_qp_delta_depth                       = pps->diff_cu_qp_delta_depth;
    pp->pps_cb_qp_offset                             = pps->pps_cb_qp_offset;
    pp->pps_cr_qp_offset                             = pps->pps_cr_qp_offset;
    pp->log2_parallel_merge_level_minus2             = pps->log2_parallel_merge_level_minus2;
    pp->num_tile_columns_minus1                      = pps->num_tile_columns_minus1;
    pp->num_tile_rows_minus1                         = pps->num_tile_rows_minus1;
    memcpy(pp->column_width_minus1, pps->column_width_minus1, sizeof(pp->column_width_minus1));
    memcpy(pp->row_height_minus1, pps->row_height_minus1, sizeof(pp->row_height_minus1));

    pp->slice_parsing_fields.bits.lists_modification_present_flag             = pps->lists_modification_present_flag;
    pp->slice_parsing_fields.bits.long_term_ref_pics_present_flag             = sps->long_term_ref_pics_present_flag;
    pp->slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag               = sps->sps_temporal_mvp_enabled_flag;
    pp->slice_parsing_fields.bits.cabac_init_present_flag                     = pps->cabac_init_present_flag;
    pp->slice_parsing_fields.bits.output_flag_present_flag                    = pps->output_flag_present_flag;
    pp->slice_parsing_fields.bits.dependent_slice_segments_enabled_flag       = pps->dependent_slice_segments_enabled_flag;
    pp->slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag    = pps->pps_slice_chroma_qp_offsets_present_flag;
    pp->slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag         = sps->sample_adaptive_offset_enabled_flag;
    pp->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag     = pps->deblocking_filter_override_enabled_flag;
    pp->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag          = pps->pps_deblocking_filter_disabled_flag;
    pp->slice_parsing_fields.bits.slice_segment_header_extension_present_flag = pps->slice_segment_header_extension_present_flag;
    pp->slice_parsing_fields.bits.RapPicFlag   = is_rap ? 1 : 0;
    pp->slice_parsing_fields.bits.IdrPicFlag   = is_idr ? 1 : 0;
    pp->slice_parsing_fields.bits.IntraPicFlag = (slice_params[0].base.LongSliceFlags.fields.slice_type == 2) ? 1 : 0;

    pp->log2_max_pic_order_cnt_lsb_minus4    = sps->log2_max_pic_order_cnt_lsb_minus4;
    pp->num_short_term_ref_pic_sets          = sps->num_short_term_ref_pic_sets;
    pp->num_long_term_ref_pic_sps            = sps->num_long_term_ref_pics_sps;
    pp->num_ref_idx_l0_default_active_minus1 = pps->num_ref_idx_l0_default_active_minus1;
    pp->num_ref_idx_l1_default_active_minus1 = pps->num_ref_idx_l1_default_active_minus1;
    pp->pps_beta_offset_div2                 = pps->pps_beta_offset_div2;
    pp->pps_tc_offset_div2                   = pps->pps_tc_offset_div2;
    pp->num_extra_slice_header_bits          = pps->num_extra_slice_header_bits;
    pp->st_rps_bits                          = st_rps_bits;

    if (dec->is_rext) {
        VAPictureParameterBufferHEVCRext *re = &pp_ext.rext;
        re->range_extension_pic_fields.bits.transform_skip_rotation_enabled_flag    = sps->transform_skip_rotation_enabled_flag;
        re->range_extension_pic_fields.bits.transform_skip_context_enabled_flag     = sps->transform_skip_context_enabled_flag;
        re->range_extension_pic_fields.bits.implicit_rdpcm_enabled_flag             = sps->implicit_rdpcm_enabled_flag;
        re->range_extension_pic_fields.bits.explicit_rdpcm_enabled_flag             = sps->explicit_rdpcm_enabled_flag;
        re->range_extension_pic_fields.bits.extended_precision_processing_flag      = sps->extended_precision_processing_flag;
        re->range_extension_pic_fields.bits.intra_smoothing_disabled_flag           = sps->intra_smoothing_disabled_flag;
        re->range_extension_pic_fields.bits.high_precision_offsets_enabled_flag     = sps->high_precision_offsets_enabled_flag;
        re->range_extension_pic_fields.bits.persistent_rice_adaptation_enabled_flag = sps->persistent_rice_adaptation_enabled_flag;
        re->range_extension_pic_fields.bits.cabac_bypass_alignment_enabled_flag     = sps->cabac_bypass_alignment_enabled_flag;
        re->range_extension_pic_fields.bits.cross_component_prediction_enabled_flag = pps->cross_component_prediction_enabled_flag;
        re->range_extension_pic_fields.bits.chroma_qp_offset_list_enabled_flag      = pps->chroma_qp_offset_list_enabled_flag;
        re->diff_cu_chroma_qp_offset_depth            = pps->diff_cu_chroma_qp_offset_depth;
        re->chroma_qp_offset_list_len_minus1          = pps->chroma_qp_offset_list_len_minus1;
        re->log2_sao_offset_scale_luma                = pps->log2_sao_offset_scale_luma;
        re->log2_sao_offset_scale_chroma              = pps->log2_sao_offset_scale_chroma;
        re->log2_max_transform_skip_block_size_minus2 = pps->log2_max_transform_skip_block_size_minus2;
        memcpy(re->cb_qp_offset_list, pps->cb_qp_offset_list, sizeof(re->cb_qp_offset_list));
        memcpy(re->cr_qp_offset_list, pps->cr_qp_offset_list, sizeof(re->cr_qp_offset_list));
    }

    // Submit to Intel VDBox fixed-function decoder in a single batched vaRenderPicture call
    VABufferID render_bufs[1 + 2 * QR_MAX_SLICES];
    unsigned int num_render_bufs = 0;
    unsigned int pic_sz = dec->is_rext ? (unsigned int)sizeof(VAPictureParameterBufferHEVCExtension)
                                       : (unsigned int)sizeof(VAPictureParameterBufferHEVC);
    VAStatus st = vaCreateBuffer(dec->va_dpy, dec->dec_ctx, VAPictureParameterBufferType, pic_sz, 1, &pp_ext, &render_bufs[num_render_bufs]);
    if (st != VA_STATUS_SUCCESS) return false;
    num_render_bufs++;

    unsigned int sp_sz = dec->is_rext ? (unsigned int)sizeof(VASliceParameterBufferHEVCExtension)
                                      : (unsigned int)sizeof(VASliceParameterBufferHEVC);
    for (uint32_t si = 0; si < n_slices; si++) {
        st = vaCreateBuffer(dec->va_dpy, dec->dec_ctx, VASliceParameterBufferType, sp_sz, 1, &slice_params[si], &render_bufs[num_render_bufs]);
        if (st != VA_STATUS_SUCCESS) {
            for (unsigned int bi = 0; bi < num_render_bufs; bi++) vaDestroyBuffer(dec->va_dpy, render_bufs[bi]);
            return false;
        }
        num_render_bufs++;
        st = vaCreateBuffer(dec->va_dpy, dec->dec_ctx, VASliceDataBufferType, slices[si].len, 1, (void *)slices[si].nal, &render_bufs[num_render_bufs]);
        if (st != VA_STATUS_SUCCESS) {
            for (unsigned int bi = 0; bi < num_render_bufs; bi++) vaDestroyBuffer(dec->va_dpy, render_bufs[bi]);
            return false;
        }
        num_render_bufs++;
    }

    st = vaBeginPicture(dec->va_dpy, dec->dec_ctx, curr_slot->surface);
    if (st != VA_STATUS_SUCCESS) {
        for (unsigned int bi = 0; bi < num_render_bufs; bi++) vaDestroyBuffer(dec->va_dpy, render_bufs[bi]);
        return false;
    }

    st = vaRenderPicture(dec->va_dpy, dec->dec_ctx, render_bufs, (int)num_render_bufs);
    for (unsigned int bi = 0; bi < num_render_bufs; bi++) vaDestroyBuffer(dec->va_dpy, render_bufs[bi]);
    if (st != VA_STATUS_SUCCESS) goto abort_picture;

    st = vaEndPicture(dec->va_dpy, dec->dec_ctx);
    if (st != VA_STATUS_SUCCESS) return false;

    // Optional VeBox / SFC HQ scaling and/or Hardware Shadow Boost Procamp (3D engine 0%):
    // Chain VeBox right after VDBox on the same VADisplay so Intel iHD schedules
    // VDBox -> VeBox GPU-side with zero intermediate CPU stall/wakeup bubble!
    PoolSlot *out_slot = curr_slot;
    uint32_t out_w = dec->disp_w;
    uint32_t out_h = dec->disp_h;
    uint32_t vpp_us = 0;
    const bool want_vpp = dec->use_vpp || dec->shadow_boost > 0;
    const bool chained_vpp = want_vpp && ensure_vpp_context(dec);
    uint64_t vpp_t0 = 0;

    if (chained_vpp) {
        vpp_t0 = mono_now_us();
        PoolSlot *vs = &dec->vpp_pool[slot_idx];
        VARectangle sr = { 0, 0, (uint16_t)dec->disp_w, (uint16_t)dec->disp_h };
        VARectangle dr = { 0, 0, (uint16_t)dec->vpp_active_w, (uint16_t)dec->vpp_active_h };
        VAProcPipelineParameterBuffer vpp;
        memset(&vpp, 0, sizeof(vpp));
        vpp.surface                = curr_slot->surface;
        vpp.surface_region         = &sr;
        vpp.output_region          = &dr;
        const bool same_size = (dec->vpp_active_w == dec->disp_w && dec->vpp_active_h == dec->disp_h);
        vpp.filter_flags           = same_size ? VA_FILTER_SCALING_FAST : VA_FILTER_SCALING_HQ;
        vpp.surface_color_standard = VAProcColorStandardBT709;
        vpp.output_color_standard  = VAProcColorStandardBT709;
        vpp.input_color_properties.color_range =
            dec->sps.video_full_range_flag ? VA_SOURCE_RANGE_FULL : VA_SOURCE_RANGE_REDUCED;
        vpp.output_color_properties.color_range = VA_SOURCE_RANGE_FULL;

        // Hardware VeBox ColorBalance Procamp for Shadow Boost / Dark Detail visibility (0% 3D GPU!)
        if (dec->shadow_boost > 0) {
            if (dec->cb_buf == VA_INVALID_ID || dec->cb_level != dec->shadow_boost) {
                if (dec->cb_buf != VA_INVALID_ID) {
                    vaDestroyBuffer(dec->va_dpy, dec->cb_buf);
                    dec->cb_buf = VA_INVALID_ID;
                }
                // Highlight-preserving Shadow Lift (B ~= 127*(1-C)):
                // Lifts dark shadow tones (0 -> ~20 / ~36) while pinning Y=255 at 255
                // so bright whites and light-gray UI elements NEVER clip/blow out!
                VAProcFilterParameterBufferColorBalance cb[3];
                memset(cb, 0, sizeof(cb));
                cb[0].type   = VAProcFilterColorBalance;
                cb[0].attrib = VAProcColorBalanceBrightness;
                cb[0].value  = (dec->shadow_boost == 1) ? 10.0f : 18.0f;
                cb[1].type   = VAProcFilterColorBalance;
                cb[1].attrib = VAProcColorBalanceContrast;
                cb[1].value  = (dec->shadow_boost == 1) ? 0.92f : 0.86f;
                cb[2].type   = VAProcFilterColorBalance;
                cb[2].attrib = VAProcColorBalanceSaturation;
                cb[2].value  = (dec->shadow_boost == 1) ? 1.05f : 1.08f;
                if (vaCreateBuffer(dec->va_dpy, dec->vpp_ctx, VAProcFilterParameterBufferType,
                                   sizeof(VAProcFilterParameterBufferColorBalance), 3, cb, &dec->cb_buf) == VA_STATUS_SUCCESS) {
                    dec->cb_level = dec->shadow_boost;
                } else {
                    dec->cb_buf = VA_INVALID_ID;
                }
            }
            if (dec->cb_buf != VA_INVALID_ID) {
                vpp.filters     = &dec->cb_buf;
                vpp.num_filters = 1;
            }
        }

        VABufferID vbuf = VA_INVALID_ID;
        if (vaCreateBuffer(dec->va_dpy, dec->vpp_ctx, VAProcPipelineParameterBufferType, sizeof(vpp), 1, &vpp, &vbuf) != VA_STATUS_SUCCESS) {
            (void)vaSyncSurface(dec->va_dpy, curr_slot->surface);
            return false;
        }
        st = vaBeginPicture(dec->va_dpy, dec->vpp_ctx, vs->surface);
        if (st == VA_STATUS_SUCCESS) {
            st = vaRenderPicture(dec->va_dpy, dec->vpp_ctx, &vbuf, 1);
            VAStatus end = vaEndPicture(dec->va_dpy, dec->vpp_ctx);
            if (st == VA_STATUS_SUCCESS) st = end;
        }
        vaDestroyBuffer(dec->va_dpy, vbuf);
        if (st != VA_STATUS_SUCCESS) {
            (void)vaSyncSurface(dec->va_dpy, curr_slot->surface);
            return false;
        }
        out_slot = vs;
        out_w    = dec->vpp_active_w;
        out_h    = dec->vpp_active_h;
    }

    int exported_fence_fd = -1;
    const uint64_t sync_start = mono_now_us();
    if (!dec->async_submit) {
        if (dec->export_fence) {
            struct dma_buf_export_sync_file ex = {
                .flags = DMA_BUF_SYNC_READ,
                .fd    = -1,
            };
            if (ioctl(out_slot->dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) == 0 && ex.fd >= 0) {
                exported_fence_fd = ex.fd;
            } else {
                // Fallback to synchronous vaSyncSurface if driver/kernel lacks sync_file export
                if (dec->service) dec->service(dec->service_ctx);
                st = vaSyncSurface(dec->va_dpy, out_slot->surface);
                if (st != VA_STATUS_SUCCESS) return false;
            }
        } else {
            // Overlap Wayland input & PipeWire audio servicing while VDBox (+ VeBox) run on GPU
            if (dec->service) dec->service(dec->service_ctx);
            st = vaSyncSurface(dec->va_dpy, out_slot->surface);
            if (st != VA_STATUS_SUCCESS) return false;
        }
    }

    uint64_t t1 = mono_now_us();
    if (chained_vpp) {
        vpp_us = (uint32_t)(t1 - vpp_t0);
    }

    // Update DPB liveness: retire old frames not in current RPS so slots recycle cleanly
    if (!is_idr) {
        for (int i = 0; i < QR_SURFACE_POOL_SIZE; i++) {
            if (!dec->pool[i].in_dpb) continue;
            bool kept = false;
            for (uint8_t r = 0; r < ref_count; r++) {
                if (pp->ReferenceFrames[r].picture_id == dec->pool[i].surface) { kept = true; break; }
            }
            if (!kept) dec->pool[i].in_dpb = false;
        }
    }

    // Update DPB entry for this slot
    curr_slot->in_dpb = true;
    curr_slot->poc    = cur_poc;

    out_frame->dmabuf_fd    = out_slot->dmabuf_fd;
    out_frame->fence_fd     = exported_fence_fd;
    out_frame->width        = out_w;
    out_frame->height       = out_h;
    out_frame->drm_format   = out_slot->drm_format;
    out_frame->drm_modifier = out_slot->drm_modifier;
    out_frame->num_planes   = out_slot->num_planes;
    for (int p = 0; p < 4; p++) {
        out_frame->offset[p] = out_slot->offset[p];
        out_frame->pitch[p]  = out_slot->pitch[p];
    }
    out_frame->sync_us = (uint32_t)(t1 - sync_start);
    out_frame->decode_us  = (uint32_t)(t1 - t0);
    out_frame->vpp_us     = vpp_us;
    dec->need_idr = false;
    out_frame->pool_generation = dec->pool_generation;
    out_frame->slot_index = slot_idx;
    out_frame->poc        = cur_poc;
    return true;

abort_picture:
    // Balance vaBeginPicture on every submission failure. Never publish
    // or reference the partially submitted surface.
    (void)vaEndPicture(dec->va_dpy, dec->dec_ctx);
    (void)vaSyncSurface(dec->va_dpy, curr_slot->surface);
    return false;
}
