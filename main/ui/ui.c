#include "ui.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static void trim_with_ellipsis(char *text, size_t capacity, int written)
{
    if (text == NULL || capacity == 0 || written < 0 || (size_t)written < capacity) {
        return;
    }

    if (capacity <= 4) {
        text[capacity - 1] = '\0';
        return;
    }

    text[capacity - 4] = '.';
    text[capacity - 3] = '.';
    text[capacity - 2] = '.';
    text[capacity - 1] = '\0';
}

static void format_into(char *dest, size_t capacity, const char *fmt, va_list args)
{
    if (dest == NULL || capacity == 0 || fmt == NULL) {
        return;
    }

    int written = vsnprintf(dest, capacity, fmt, args);
    trim_with_ellipsis(dest, capacity, written);
}

static void append_line(bs_ui_frame_t *frame, bs_ui_line_style_t style, const char *fmt, va_list args)
{
    if (frame == NULL || fmt == NULL || frame->line_count >= BS_UI_MAX_LINES) {
        return;
    }

    bs_ui_line_t *line = &frame->lines[frame->line_count];
    memset(line, 0, sizeof(*line));

    bs_ui_text_segment_t *segment = &line->segments[0];
    segment->style = style == BS_UI_LINE_STYLE_SELECTED ? BS_UI_LINE_STYLE_NORMAL : style;
    format_into(segment->text, sizeof(segment->text), fmt, args);
    line->background_style = style == BS_UI_LINE_STYLE_SELECTED ? BS_UI_LINE_STYLE_SELECTED : BS_UI_LINE_STYLE_NORMAL;
    line->segment_count = 1;
    frame->line_count++;
}

static void copy_segment(bs_ui_text_segment_t *dest, const bs_ui_segment_spec_t *src)
{
    if (dest == NULL || src == NULL || src->text == NULL) {
        return;
    }

    dest->style = src->style == BS_UI_LINE_STYLE_SELECTED ? BS_UI_LINE_STYLE_NORMAL : src->style;
    int written = snprintf(dest->text, sizeof(dest->text), "%s", src->text);
    trim_with_ellipsis(dest->text, sizeof(dest->text), written);
}

void bs_ui_frame_reset(bs_ui_frame_t *frame, const char *title)
{
    memset(frame, 0, sizeof(*frame));
    frame->progress_percent = -1;

    int written = snprintf(frame->title, sizeof(frame->title), "%s", title != NULL ? title : "baitnswitch");
    trim_with_ellipsis(frame->title, sizeof(frame->title), written);
}

void bs_ui_frame_add_line(bs_ui_frame_t *frame, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    append_line(frame, BS_UI_LINE_STYLE_NORMAL, fmt, args);
    va_end(args);
}

void bs_ui_frame_add_styled_line(bs_ui_frame_t *frame, bs_ui_line_style_t style, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    append_line(frame, style, fmt, args);
    va_end(args);
}

void bs_ui_frame_add_segments(bs_ui_frame_t *frame,
                              bs_ui_line_style_t background_style,
                              const bs_ui_segment_spec_t *segments,
                              size_t segment_count)
{
    if (frame == NULL || segments == NULL || segment_count == 0 || frame->line_count >= BS_UI_MAX_LINES) {
        return;
    }

    bs_ui_line_t *line = &frame->lines[frame->line_count];
    memset(line, 0, sizeof(*line));

    line->background_style = background_style;
    for (size_t i = 0; i < segment_count && i < BS_UI_MAX_SEGMENTS; ++i) {
        if (segments[i].text == NULL || segments[i].text[0] == '\0') {
            continue;
        }

        copy_segment(&line->segments[line->segment_count], &segments[i]);
        line->segment_count++;
    }

    if (line->segment_count == 0) {
        return;
    }

    frame->line_count++;
}

void bs_ui_frame_set_footer(bs_ui_frame_t *frame, const char *fmt, ...)
{
    if (frame == NULL || fmt == NULL) {
        return;
    }

    va_list args;
    va_start(args, fmt);
    format_into(frame->footer, sizeof(frame->footer), fmt, args);
    va_end(args);
}

void bs_ui_frame_set_progress(bs_ui_frame_t *frame, int progress_percent)
{
    if (frame == NULL) {
        return;
    }

    if (progress_percent < 0) {
        frame->progress_percent = -1;
    } else if (progress_percent > 100) {
        frame->progress_percent = 100;
    } else {
        frame->progress_percent = progress_percent;
    }
}
