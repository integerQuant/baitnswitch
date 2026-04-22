#pragma once

#include "bs_types.h"

void bs_ui_frame_reset(bs_ui_frame_t *frame, const char *title);
void bs_ui_frame_add_line(bs_ui_frame_t *frame, const char *fmt, ...);
void bs_ui_frame_add_styled_line(bs_ui_frame_t *frame, bs_ui_line_style_t style, const char *fmt, ...);
void bs_ui_frame_add_segments(bs_ui_frame_t *frame,
                              bs_ui_line_style_t background_style,
                              const bs_ui_segment_spec_t *segments,
                              size_t segment_count);
void bs_ui_frame_set_footer(bs_ui_frame_t *frame, const char *fmt, ...);
void bs_ui_frame_set_progress(bs_ui_frame_t *frame, int progress_percent);
