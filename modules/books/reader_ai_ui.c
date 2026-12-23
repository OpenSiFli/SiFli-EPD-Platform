#include "reader_ai.h"
#include "reader_controls.h"
#include "../common/reader/reader.h"
#include "document/document_view.h"
#include "platform/epd_keyboard.h"
#include "platform/epd_locale.h"
#include "platform/epd_memory.h"
#ifdef BUILD_DLMODULE
#include "chat_markdown.h"
#include "reader_aloud.h"
#endif
#include <ctype.h>

enum { AI_SEND=-800,AI_STOP=-801,AI_READ=-802,AI_VOICE=-803,AI_SERVICE=-804,
       AI_CONTEXT=-805,AI_SUMMARY=-806,AI_CHARACTER=-807,AI_BACKGROUND=-808,
       AI_RETRY=-809,AI_LATEST=-810 };
static struct {
    lv_obj_t *root,*body,*input,*keyboard,*composer,*model,*state,*send,*speaker,*context,*quote,*welcome,*retry,*latest;
    lv_obj_t *q_boxes[BOOK_AI_TURNS],*a_boxes[BOOK_AI_TURNS];
    lv_obj_t *questions[BOOK_AI_TURNS],*answers[BOOK_AI_TURNS];
#ifdef BUILD_DLMODULE
    chat_markdown_t *answer_md[BOOK_AI_TURNS];
#endif
    size_t answer_len[BOOK_AI_TURNS];
    char *scratch,*page_text;
    unsigned count;
    uint32_t revision,generation,last_update,locale_revision;
    book_ai_status_t last_status;
    int message_width,kb_x,kb_y,kb_w,kb_max_h,chat_x,chat_w,body_pad;
    bool landscape,keyboard_visible,expanded,scroll_anim_active;
    bool following,scrolling_programmatically,rebuilding,force,last_auto_read,last_authorized;
} ui;
static void editor_event(lv_event_t *event);
static void update_latest_visibility(void)
{
    if (!ui.latest) return;
    bool show_btn = !ui.following && ui.count > 0 && !ui.keyboard_visible;
    if (show_btn) lv_obj_remove_flag(ui.latest, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(ui.latest, LV_OBJ_FLAG_HIDDEN);
}
static void scroll_to_latest(void)
{
    if (!ui.body) return;
    ui.scrolling_programmatically = true;
    lv_obj_update_layout(ui.body);
    int target = LV_MAX(0, (int)lv_obj_get_scroll_y(ui.body) + (int)lv_obj_get_scroll_bottom(ui.body));
    lv_obj_scroll_to_y(ui.body, target, LV_ANIM_OFF);
    ui.scrolling_programmatically = false;
    ui.following = true;
    update_latest_visibility();
}
static void body_scroll_event(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_SCROLL_BEGIN)
    {
        if (!ui.scrolling_programmatically && !ui.scroll_anim_active && current && current->screen)
            ui.scroll_anim_active = epd_app_animation_begin(current->screen);
        return;
    }
    if (code == LV_EVENT_SCROLL_END)
    {
        if (ui.scroll_anim_active)
        {
            ui.scroll_anim_active = false;
            epd_app_animation_end(current ? current->screen : NULL);
        }
        return;
    }
    if (!ui.scrolling_programmatically && !ui.rebuilding && ui.body)
    {
        ui.following = lv_obj_get_scroll_bottom(ui.body) <= epd_ui_px(24);
        update_latest_visibility();
    }
}
static void ensure_keyboard(void)
{
    if(ui.keyboard || !ui.root || !ui.input)return;
    epd_keyboard_config_t config={.mode=EPD_KEYBOARD_TEXT,.chinese=true,.voice=true};
    ui.keyboard=epd_keyboard_create(ui.root,ui.input,&config);
    if(!ui.keyboard)return;
    if(ui.landscape){
        int preferred=epd_keyboard_preferred_height(ui.keyboard);
        lv_obj_set_pos(ui.keyboard,ui.kb_x,ui.kb_y);
        lv_obj_set_size(ui.keyboard,ui.kb_w,LV_CLAMP(1,preferred,ui.kb_max_h));
    }
    lv_obj_add_event_cb(ui.keyboard,editor_event,LV_EVENT_READY,NULL);
    lv_obj_add_event_cb(ui.keyboard,editor_event,LV_EVENT_CANCEL,NULL);
}
static int ai_portrait_bottom(void)
{
    lv_area_t area;
    epd_ui_content_area(current ? current->screen : NULL, &area);
    return (int)(area.y2 + 1);
}
static void place_latest_button(void)
{
    if (!ui.latest || !ui.body) return;
    int bw = 160, bh = 52;
    int bx = ui.chat_x + (ui.chat_w - bw) / 2;
    int by = (int)lv_obj_get_y(ui.body) + (int)lv_obj_get_height(ui.body) - bh - 10;
    lv_obj_set_pos(ui.latest, bx, LV_MAX((int)lv_obj_get_y(ui.body) + 8, by));
    lv_obj_set_size(ui.latest, bw, bh);
}
static void keyboard_layout(bool visible)
{
    if(visible)ensure_keyboard();
    visible=visible && ui.keyboard;
    ui.keyboard_visible=visible;
    if(!ui.landscape){
        int screen_bottom=ai_portrait_bottom();
        int top=visible?56:184;
        int panel_h=LV_MAX(400,screen_bottom-top);
        lv_obj_set_pos(ui.root,0,top);lv_obj_set_size(ui.root,684,panel_h);
        int height=ui.keyboard?epd_keyboard_preferred_height(ui.keyboard):0;
        if(ui.keyboard){
            lv_obj_set_size(ui.keyboard,684,height);
            lv_obj_align(ui.keyboard,LV_ALIGN_BOTTOM_MID,0,0);
        }
        int bottom=panel_h-(visible?height:0);
        lv_obj_set_pos(ui.composer,0,bottom-120);
        lv_obj_set_height(ui.body,LV_MAX(48,bottom-416));
        lv_obj_set_y(ui.state,bottom-164);
        lv_obj_set_y(ui.retry,bottom-184);
        place_latest_button();
    }
    if(ui.keyboard){
        if(visible)lv_obj_remove_flag(ui.keyboard,LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(ui.keyboard,LV_OBJ_FLAG_HIDDEN);
    }
    update_latest_visibility();
    if (ui.following && ui.count) scroll_to_latest();
}
static void send_text(const char *question)
{
    if(!ui.input)return;
    if(!question)question=lv_textarea_get_text(ui.input);
    while(*question && isspace((unsigned char)*question))++question;
    if(!*question)return;
    if(books_ai_send(question)){
        ui.following=true;
        lv_textarea_set_text(ui.input,"");keyboard_layout(false);
        ui.force=true;books_ai_ui_process();
    }
}
static void editor_event(lv_event_t *event)
{
    if(!ui.root)return;
    lv_event_code_t code=lv_event_get_code(event);
    if(code==LV_EVENT_VALUE_CHANGED){books_ai_draft(lv_textarea_get_text(ui.input));return;}
    if(code==LV_EVENT_CLICKED){keyboard_layout(true);return;}
    if(code==LV_EVENT_READY){send_text(NULL);return;}
    if(code==LV_EVENT_CANCEL){books_ai_draft(lv_textarea_get_text(ui.input));keyboard_layout(false);}
    if(code==LV_EVENT_SCROLL_BEGIN){
        /* Keep native caret-follow, but skip intermediate scroll positions. */
        lv_anim_t *scroll=lv_event_get_param(event);
        if(scroll){scroll->start_value=scroll->end_value;scroll->duration=0;}
    }
}
static void ensure_quote(void)
{
    if (ui.quote || !ui.body || !ui.page_text) return;
    lv_obj_t *card = panel_create(ui.body, 0, 0, ui.message_width, 1);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_bg_color(card, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x666666), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *bar = panel_create(card, 12, 12, 3, 24);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x333333), 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    const char *quote_src = ui.page_text;
#ifdef BUILD_DLMODULE
    char *cleaned = epd_app_alloc(BOOK_AI_CONTEXT, EPD_APP_PSRAM);
    if (cleaned)
    {
        if (books_aloud_clean_text(ui.page_text, cleaned, BOOK_AI_CONTEXT) > 0)
            quote_src = cleaned;
    }
#endif
    lv_obj_t *txt = label_create(card, quote_src, 26, 12, LV_MAX(1, ui.message_width - 40), ui_font_caption());
#ifdef BUILD_DLMODULE
    epd_app_free(cleaned);
#endif
    lv_label_set_long_mode(txt, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(txt, LV_SIZE_CONTENT);
    lv_obj_set_style_text_color(txt, lv_color_hex(0x333333), 0);
    lv_obj_set_style_text_line_space(txt, 6, 0);
    lv_obj_update_layout(txt);
    int h = LV_MAX(40, (int)lv_obj_get_height(txt)) + 24;
    lv_obj_set_height(bar, LV_MAX(16, h - 24));
    lv_obj_set_size(card, ui.message_width, h);
    ui.quote = card;
}
static void clear_turns(void)
{
    ui.rebuilding = true;
    for (unsigned i = 0; i < ui.count; ++i)
    {
        if (ui.q_boxes[i]) lv_obj_delete(ui.q_boxes[i]);
        if (ui.a_boxes[i]) lv_obj_delete(ui.a_boxes[i]);
    }
    memset(ui.q_boxes, 0, sizeof(ui.q_boxes));
    memset(ui.a_boxes, 0, sizeof(ui.a_boxes));
    memset(ui.questions, 0, sizeof(ui.questions));
    memset(ui.answers, 0, sizeof(ui.answers));
#ifdef BUILD_DLMODULE
    memset(ui.answer_md, 0, sizeof(ui.answer_md));
#endif
    memset(ui.answer_len, 0, sizeof(ui.answer_len));
    ui.count = 0;
    ui.rebuilding = false;
}
static bool create_turn(unsigned i, const char *question)
{
    const lv_font_t *q_font = ui.landscape ? ui_font_small() : ui_font_body();
    int pad = ui.landscape ? 14 : 18;
    int max_qw = ui.message_width * 74 / 100;
    lv_point_t qsz = {0};
    lv_text_get_size(&qsz, question, q_font, 0, epd_ui_px(6), LV_MAX(1, max_qw - pad * 2), LV_TEXT_FLAG_NONE);
    int qw = LV_MIN(max_qw, LV_MAX(epd_ui_touch(64), (int)qsz.x + pad * 2));
    lv_obj_t *qbox = panel_create(ui.body, 0, 0, qw, 1);
    if (!qbox) return false;
    lv_obj_set_style_bg_color(qbox, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(qbox, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(qbox, 0, 0);
    lv_obj_set_style_radius(qbox, 22, 0);
    lv_obj_remove_flag(qbox, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *qlbl = label_create(qbox, question, pad, pad, LV_MAX(1, qw - pad * 2), q_font);
    lv_label_set_long_mode(qlbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(qlbl, LV_SIZE_CONTENT);
    lv_obj_set_style_text_color(qlbl, lv_color_white(), 0);
    lv_obj_set_style_text_line_space(qlbl, epd_ui_px(6), 0);
    lv_obj_update_layout(qlbl);
    int qh = LV_MAX(epd_ui_px(32), (int)lv_obj_get_height(qlbl)) + pad * 2;
    lv_obj_set_size(qbox, qw, qh);

    int aw = ui.message_width - epd_ui_px(4);
    int text_top = ui.landscape ? 58 : 66;
    lv_obj_t *abox = panel_create(ui.body, 0, 0, aw, 1);
    if (!abox) { lv_obj_delete(qbox); return false; }
    lv_obj_set_style_bg_color(abox, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(abox, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(abox, 1, 0);
    lv_obj_set_style_border_color(abox, lv_color_hex(0x666666), 0);
    lv_obj_set_style_radius(abox, 22, 0);
    lv_obj_remove_flag(abox, LV_OBJ_FLAG_CLICKABLE);

    int mark_y = ui.landscape ? 6 : 10;
    lv_obj_t *mark = icon_create(abox, book_icon_source(BOOK_ICON_AI), pad, mark_y);
    if (mark) lv_obj_remove_flag(mark, LV_OBJ_FLAG_CLICKABLE);
    const lv_font_t *cap = ui_font_caption();
    lv_obj_t *speaker_lbl = label_create(abox, "AI", pad + 56,
        mark_y + LV_MAX(0, (48 - (int)cap->line_height) / 2), 60, cap);
    lv_obj_set_style_text_color(speaker_lbl, lv_color_hex(0x444444), 0);

#ifdef BUILD_DLMODULE
    chat_markdown_t *md = chat_markdown_create(abox);
    if (!md) { lv_obj_delete(qbox); lv_obj_delete(abox); return false; }
    lv_obj_t *ans = chat_markdown_root(md);
    lv_obj_set_pos(ans, pad, text_top);
    lv_obj_set_width(ans, LV_MAX(1, aw - pad * 2));
    ui.answer_md[i] = md;
#else
    lv_obj_t *ans = label_create(abox, "", pad, text_top, LV_MAX(1, aw - pad * 2),
                                 ui.landscape ? ui_font_small() : ui_font_body());
    lv_label_set_long_mode(ans, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(ans, LV_SIZE_CONTENT);
    lv_obj_set_style_text_line_space(ans, epd_ui_px(8), 0);
#endif

    ui.q_boxes[i] = qbox;
    ui.a_boxes[i] = abox;
    ui.questions[i] = qlbl;
    ui.answers[i] = ans;
    ui.answer_len[i] = SIZE_MAX;
    return true;
}
static void empty_error(lv_obj_t *root,const char *error)
{
    label_create(root,error,32,200,620,ui_font_small());
}
void books_ai_ui_open(lv_obj_t *parent)
{
    memset(&ui,0,sizeof(ui));
#ifdef BUILD_DLMODULE
    books_aloud_stop();
#endif
    lv_obj_t *overlay=parent;
    int width=lv_obj_get_width(overlay),height=lv_obj_get_height(overlay);
    if(width<=0 || height<=0){
        lv_obj_update_layout(overlay);
        width=lv_obj_get_width(overlay);height=lv_obj_get_height(overlay);
    }
    bool landscape=width>height;
    ui.landscape=landscape;
    const int margin=24,gap=12,icon=72,body_pad=8;
    const int retry_width=114,retry_height=64;
    int top=landscape?32:184;
    int screen_bottom=landscape?height:ai_portrait_bottom();
    int panel_height=LV_MAX(400,screen_bottom-top);
    int bottom=panel_height-40; /* Keep the landscape controls clear of the bottom edge. */
    int header_y=landscape?8:14;
    int close_x=landscape?width-margin-icon:596;
    int compose_width=landscape?width*9/16:684;
    int chat_width=landscape?width-compose_width-3*margin:636;
    int compose_x=landscape?2*margin+chat_width:0;
    int row_y=landscape?92:104;
    ui.chat_x=margin;
    ui.chat_w=chat_width;
    ui.body_pad=body_pad;
    ui.message_width=landscape?chat_width-2*body_pad:chat_width-2*body_pad;
    ui.following=true;

    parent=panel_create(overlay,0,top,landscape?width:684,panel_height);ui.root=parent;
    lv_obj_set_style_radius(parent,28,0);lv_obj_set_style_border_width(parent,2,0);
    lv_obj_set_style_border_color(parent,lv_color_black(),0);
    lv_obj_set_style_bg_color(parent,lv_color_white(),0);lv_obj_set_style_bg_opa(parent,LV_OPA_COVER,0);
    if(!landscape){
        lv_obj_t *grab=panel_create(parent,(684-56)/2,10,56,5);
        lv_obj_set_style_bg_color(grab,lv_color_hex(0x555555),0);
        lv_obj_set_style_border_width(grab,0,0);
        lv_obj_set_style_radius(grab,LV_RADIUS_CIRCLE,0);
        lv_obj_remove_flag(grab,LV_OBJ_FLAG_CLICKABLE);
    }
    const lv_font_t *title=ui_font_body();
    label_create(parent,BR(ai),landscape?margin:32,landscape?header_y+(icon-title->line_height)/2:36,
                 landscape?chat_width-icon-gap:170,title);
    lv_obj_t *close=books_icon_button(parent,close_x,header_y,icon,icon,BOOK_ICON_CLOSE,BOOKS_MENU_BACK);
    epd_app_input_back(current && current->reader_panel ? current->reader_panel : overlay,close);
    if(!books_ai_init(books_service)){empty_error(parent,BR(ai_unavailable));return;}
    ui.page_text=epd_app_alloc(BOOK_AI_CONTEXT,EPD_APP_PSRAM);
    ui.scratch=epd_app_alloc(EPD_AI_TEXT_LIMIT+1,EPD_APP_PSRAM);
    if(!ui.page_text || !ui.scratch){empty_error(parent,BR(ai_memory));return;}
    const ui_reader_view_t *reading=ui_reader_view();
    bool extracted=false;
    if(!ui_reader_waiting()){
        if(document_view_active())extracted=epd_reader_page_text(ui.page_text,BOOK_AI_CONTEXT);
        else if(reading->text && strlen(reading->text)<BOOK_AI_CONTEXT){strcpy(ui.page_text,reading->text);extracted=true;}
    }
    if(!extracted){empty_error(parent,BR(ai_extract));return;}
    if(!ui.page_text[0]){empty_error(parent,BR(ai_empty));return;}
    if(!books_ai_bind(ui_reader_identity(),reading->title,reading->page,ui.page_text)){empty_error(parent,BR(ai_busy));return;}
    books_ai_refresh_profiles();
    ui.speaker=books_icon_button(parent,landscape?margin+chat_width-icon:202,header_y,icon,icon,BOOK_ICON_SPEAKER,AI_READ);
    int model_width=landscape?compose_width-icon-gap:300;
    ui.model=button_create(parent,landscape?compose_x:290,landscape?header_y:20,
                           model_width,landscape?icon:64,BR(ai_configure),AI_SERVICE);
    lv_obj_set_style_border_width(ui.model,0,0);
    lv_obj_t *model_label=lv_obj_get_child(ui.model,0);lv_obj_set_width(model_label,model_width-16);
    lv_obj_set_style_text_font(model_label,ui_font_caption(),0);lv_label_set_long_mode(model_label,LV_LABEL_LONG_DOT);

    int context_height=landscape?84:106;
    int name_y=landscape?8:12;
    int context_width=chat_width-38;
    const lv_font_t *small=ui_font_small(),*caption=ui_font_caption();
    ui.context=button_create(parent,margin,row_y,chat_width,context_height,NULL,AI_CONTEXT);
    lv_obj_set_style_radius(ui.context,18,0);lv_obj_set_style_border_width(ui.context,1,0);
    lv_obj_t *name=label_create(ui.context,reading->title,16,name_y,context_width,small);
    lv_label_set_long_mode(name,LV_LABEL_LONG_DOT);
    char context[128];
    if (reading->page) snprintf(context,sizeof(context),"%s %u · %s",BR(page),reading->page,BR(ai_context));
    else snprintf(context,sizeof(context),"%u%% · %s",reading->percent,BR(ai_context));
    label_create(ui.context,context,16,landscape?name_y+small->line_height+4:58,context_width,caption);

    int retry_x=margin+chat_width-retry_width;
    int retry_y=landscape?bottom-retry_height:1032;
    int chat_y=landscape?row_y+context_height+gap:224;
    int chat_height=landscape?LV_MAX(1,retry_y-gap-chat_y):836;
    ui.body=panel_create(parent,margin,chat_y,chat_width,chat_height);
    lv_obj_set_style_border_width(ui.body,0,0);
    lv_obj_set_style_pad_left(ui.body,body_pad,0);
    lv_obj_set_style_pad_right(ui.body,body_pad,0);
    lv_obj_set_style_pad_top(ui.body,0,0);
    lv_obj_set_style_pad_bottom(ui.body,16,0);
    lv_obj_add_flag(ui.body,LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ui.body,LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_set_scroll_dir(ui.body,LV_DIR_VER);
    lv_obj_set_scrollbar_mode(ui.body,LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(ui.body,body_scroll_event,LV_EVENT_SCROLL,NULL);
    lv_obj_add_event_cb(ui.body,body_scroll_event,LV_EVENT_SCROLL_BEGIN,NULL);
    lv_obj_add_event_cb(ui.body,body_scroll_event,LV_EVENT_SCROLL_END,NULL);

    ui.welcome=panel_create(ui.body,0,8,ui.message_width,landscape?308:348);
    lv_obj_set_style_border_width(ui.welcome,0,0);
    label_create(ui.welcome,BR(ai_welcome),0,0,ui.message_width,ui_font_title());
    const char *suggestions[]={BR(ai_summary),BR(ai_character),BR(ai_background)};
    int suggestion_height=landscape?72:76;
    for(unsigned i=0;i<3;++i){
        int y=(landscape?56:66)+(suggestion_height+gap)*(int)i;
        lv_obj_t *b=button_create(ui.welcome,0,y,ui.message_width,suggestion_height,suggestions[i],AI_SUMMARY-(int)i);
        lv_obj_set_style_radius(b,18,0);lv_obj_t *text=lv_obj_get_child(b,0);
        lv_obj_set_style_text_font(text,small,0);lv_obj_set_width(text,ui.message_width-32);
        if(landscape)lv_obj_set_height(text,LV_SIZE_CONTENT);
        lv_label_set_long_mode(text,landscape?LV_LABEL_LONG_WRAP:LV_LABEL_LONG_DOT);
    }

    ui.latest=button_create(parent,0,0,160,52,BR(ai_latest),AI_LATEST);
    lv_obj_set_style_radius(ui.latest,LV_RADIUS_CIRCLE,0);
    lv_obj_set_style_border_width(ui.latest,1,0);
    lv_obj_set_style_border_color(ui.latest,lv_color_hex(0x444444),0);
    lv_obj_set_style_bg_color(ui.latest,lv_color_white(),0);
    lv_obj_set_style_bg_opa(ui.latest,LV_OPA_COVER,0);
    lv_obj_set_style_text_font(lv_obj_get_child(ui.latest,0),caption,0);
    place_latest_button();
    lv_obj_add_flag(ui.latest,LV_OBJ_FLAG_HIDDEN);

    ui.state=label_create(parent,"",32,landscape?retry_y+(retry_height-caption->line_height)/2:1052,
                          landscape?retry_x-32-gap:506,caption);
    lv_label_set_long_mode(ui.state,LV_LABEL_LONG_DOT);
    ui.retry=button_create(parent,retry_x,retry_y,retry_width,retry_height,BR(retry),AI_RETRY);
    lv_obj_add_flag(ui.retry,LV_OBJ_FLAG_HIDDEN);

    int compose_y=landscape?row_y:1096,compose_height=landscape?108:120;
    int input_x=84,input_y=landscape?8:12,send_x=compose_width-84;
    int action_height=80,action_y=(compose_height-action_height)/2;
    ui.composer=panel_create(parent,compose_x,compose_y,compose_width,compose_height);
    lv_obj_set_style_border_width(ui.composer,1,0);
    books_icon_button(ui.composer,8,action_y,icon,action_height,BOOK_ICON_MIC,AI_VOICE);
    ui.input=lv_textarea_create(ui.composer);
    if(landscape){
        epd_app_object_init(ui.input);
        lv_obj_add_flag(ui.input,LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(ui.input,lv_color_white(),0);
        lv_obj_set_style_bg_opa(ui.input,LV_OPA_COVER,0);
        lv_obj_set_style_text_color(ui.input,lv_color_black(),0);
        lv_obj_set_style_anim_duration(ui.input,0,LV_PART_CURSOR);
        lv_obj_set_style_border_width(ui.input,2,LV_PART_CURSOR|LV_STATE_FOCUSED);
        lv_obj_set_style_border_color(ui.input,lv_color_black(),LV_PART_CURSOR);
        lv_obj_set_style_border_side(ui.input,LV_BORDER_SIDE_LEFT,LV_PART_CURSOR);
        lv_obj_add_event_cb(ui.input,editor_event,LV_EVENT_SCROLL_BEGIN,NULL);
    }
    lv_obj_remove_flag(ui.input,LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_set_scrollbar_mode(ui.input,LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_pos(ui.input,input_x,input_y);
    lv_obj_set_size(ui.input,send_x-input_x-8,compose_height-2*input_y);
    lv_obj_set_style_text_font(ui.input,small,0);lv_obj_set_style_radius(ui.input,18,0);
    lv_obj_set_style_border_width(ui.input,1,0);lv_obj_set_style_border_color(ui.input,lv_color_hex(0x666666),0);
    lv_obj_set_style_pad_all(ui.input,12,0);
    lv_textarea_set_max_length(ui.input,BOOK_AI_INPUT_CHARS);lv_textarea_set_placeholder_text(ui.input,BR(ai_hint));
    books_ai_get_draft(ui.scratch,EPD_AI_TEXT_LIMIT+1);lv_textarea_set_text(ui.input,ui.scratch);
    lv_obj_add_event_cb(ui.input,editor_event,LV_EVENT_VALUE_CHANGED,NULL);
    lv_obj_add_event_cb(ui.input,editor_event,LV_EVENT_CLICKED,NULL);
    ui.send=books_icon_button(ui.composer,send_x,action_y,icon,action_height,BOOK_ICON_SEND,AI_SEND);
    ui.kb_x=compose_x;
    ui.kb_y=compose_y+compose_height+gap;
    ui.kb_w=compose_width;
    ui.kb_max_h=LV_MAX(1,bottom-ui.kb_y);
    keyboard_layout(false);ui.revision=UINT32_MAX;ui.force=true;books_ai_ui_process();
}
static const char *ai_error_text(epd_ai_error_t err)
{
    switch(err){
    case EPD_AI_INVALID: return BR(ai_err_invalid);
    case EPD_AI_UNSUPPORTED: return BR(ai_err_unsupported);
    case EPD_AI_UNAUTHORIZED: return BR(ai_err_unauthorized);
    case EPD_AI_BUSY: return BR(ai_err_busy);
    case EPD_AI_NO_MEMORY: return BR(ai_err_memory);
    case EPD_AI_NO_NETWORK: case EPD_AI_DNS: case EPD_AI_CONNECT: return BR(ai_err_network);
    case EPD_AI_TLS: return BR(ai_err_tls);
    case EPD_AI_AUTH: return BR(ai_err_auth);
    case EPD_AI_RATE_LIMIT: return BR(ai_err_rate_limit);
    case EPD_AI_SERVER: return BR(ai_err_server);
    case EPD_AI_PROTOCOL: return BR(ai_err_protocol);
    case EPD_AI_LIMIT: return BR(ai_err_limit);
    case EPD_AI_TIMEOUT: return BR(ai_err_timeout);
    case EPD_AI_CANCELLED: return BR(ai_stopped);
    case EPD_AI_INCOMPLETE: return BR(ai_err_incomplete);
    case EPD_AI_STORAGE: return BR(ai_err_storage);
    case EPD_AI_NOT_FOUND: return BR(ai_err_not_found);
    default: return epd_ai_error_name(err);
    }
}
static const char *speech_error_text(epd_speech_error_t err)
{
    switch(err){
    case EPD_SPEECH_OK: case EPD_SPEECH_CANCELLED: return "";
    case EPD_SPEECH_NOT_CONFIGURED: return BR(ai_speech_setup);
    case EPD_SPEECH_BUSY: return BR(ai_speech_busy);
    case EPD_SPEECH_AUTH: return BR(ai_err_auth);
    case EPD_SPEECH_QUOTA: return BR(ai_speech_quota);
    case EPD_SPEECH_NO_NETWORK: case EPD_SPEECH_CONNECT: return BR(ai_err_network);
    case EPD_SPEECH_TLS: return BR(ai_err_tls);
    case EPD_SPEECH_NO_MEMORY: return BR(ai_err_memory);
    case EPD_SPEECH_TEXT_TOO_LONG: return BR(ai_speech_full);
    case EPD_SPEECH_TIMEOUT: case EPD_SPEECH_OUTPUT_TIMEOUT: return BR(ai_err_timeout);
    default: return BR(ai_speech_failed);
    }
}
void books_ai_ui_process(void)
{
    if(!ui.root || !ui.body || !ui.scratch)return;
    book_ai_view_t view;books_ai_view(&view);
    uint32_t locale_rev=epd_locale_revision();
    bool locale_changed=ui.locale_revision!=locale_rev;
    bool urgent = locale_changed || ui.force || ui.revision == UINT32_MAX ||
                  view.generation != ui.generation || view.count != ui.count ||
                  view.status != ui.last_status || view.auto_read != ui.last_auto_read ||
                  view.authorized != ui.last_authorized;
    if(!urgent){
        if(view.revision == ui.revision) return;
        if(view.status == BOOK_AI_STREAMING && lv_tick_elaps(ui.last_update) < 350) return;
    }

    bool follow = ui.following;
    int old_scroll = (int)lv_obj_get_scroll_y(ui.body);
    if(view.generation != ui.generation){
        clear_turns();
        ui.generation = view.generation;
    }

    ui.rebuilding = true;
    int y = 8;
    int gap = ui.landscape ? 16 : 22;
    int pad = ui.landscape ? 14 : 18;
    int text_top = ui.landscape ? 58 : 66;
    int aw = ui.message_width - epd_ui_px(4);

    if (ui.expanded)
    {
        ensure_quote();
        if (ui.quote)
        {
            lv_obj_remove_flag(ui.quote, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(ui.quote, 0, y);
            y += (int)lv_obj_get_height(ui.quote) + gap;
        }
    }
    else if (ui.quote)
    {
        lv_obj_add_flag(ui.quote, LV_OBJ_FLAG_HIDDEN);
    }

    if (view.count) lv_obj_add_flag(ui.welcome, LV_OBJ_FLAG_HIDDEN);
    else
    {
        lv_obj_remove_flag(ui.welcome, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(ui.welcome, 0, y);
    }

    for (unsigned i = 0; i < view.count && i < BOOK_AI_TURNS; ++i)
    {
        bool created = i >= ui.count;
        if (created)
        {
            books_ai_message(i, false, ui.scratch, EPD_AI_TEXT_LIMIT + 1);
            if (!create_turn(i, ui.scratch)) break;
            ui.count = i + 1;
        }
        bool is_last = (i + 1 == view.count);
        if (created || is_last || ui.force || ui.revision == UINT32_MAX)
        {
            books_ai_message(i, true, ui.scratch, EPD_AI_TEXT_LIMIT + 1);
            size_t len = strlen(ui.scratch);
            const char *display = len ? ui.scratch :
                (is_last && view.busy ? BR(ai_wait) : "");
            size_t display_len = strlen(display);
            bool need_paint = created || ui.force || len != ui.answer_len[i] ||
                              (is_last && len == 0 && view.status != ui.last_status);
            if (need_paint)
            {
#ifdef BUILD_DLMODULE
                if (ui.answer_md[i])
                    chat_markdown_update(ui.answer_md[i], display, display_len, LV_MAX(1, aw - pad * 2));
#else
                (void)display_len;
                text_update(ui.answers[i], display);
#endif
                ui.answer_len[i] = len;
            }
        }
        int qw = (int)lv_obj_get_width(ui.q_boxes[i]);
        int qh = (int)lv_obj_get_height(ui.q_boxes[i]);
        lv_obj_set_pos(ui.q_boxes[i], ui.message_width - qw, y);
        y += qh + (ui.landscape ? 12 : 16);

        bool hide_answer = !ui.answer_len[i] && !(is_last && view.busy);
        if (hide_answer)
        {
            lv_obj_add_flag(ui.a_boxes[i], LV_OBJ_FLAG_HIDDEN);
        }
        else
        {
            lv_obj_remove_flag(ui.a_boxes[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_update_layout(ui.answers[i]);
            int ah = LV_MAX(epd_ui_px(32), (int)lv_obj_get_height(ui.answers[i])) + text_top + pad;
            lv_obj_set_pos(ui.a_boxes[i], 0, y);
            lv_obj_set_size(ui.a_boxes[i], aw, ah);
            y += ah + gap;
        }
    }

    text_update(lv_obj_get_child(ui.model,0),view.authorized?view.model:BR(ai_configure));
    /* High-contrast E-Ink state for auto-read toggle (solid black pill vs tonal outline).
     * EPIC render-list ignores image_recolor on I4/ARGB8888 images, so swap to
     * the pre-baked white-palette I4 asset when active. */
    lv_obj_set_style_radius(ui.speaker,LV_RADIUS_CIRCLE,0);
    lv_obj_set_style_bg_opa(ui.speaker,LV_OPA_COVER,0);
    lv_obj_set_style_bg_color(ui.speaker,view.auto_read?lv_color_black():lv_color_white(),0);
    lv_obj_set_style_border_width(ui.speaker,view.auto_read?0:1,0);
    lv_obj_set_style_border_color(ui.speaker,lv_color_hex(0x555555),0);
    lv_obj_t *speaker=lv_obj_get_child(ui.speaker,0);
    lv_obj_set_style_opa(speaker,LV_OPA_COVER,0);
    lv_image_set_src(speaker,book_icon_source_inverted(BOOK_ICON_SPEAKER,view.auto_read));
    lv_image_set_src(lv_obj_get_child(ui.send,0),book_icon_source(view.busy?BOOK_ICON_STOP:BOOK_ICON_SEND));
    if(locale_changed && ui.input)lv_textarea_set_placeholder_text(ui.input,BR(ai_hint));
    if(locale_changed && ui.latest)text_update(lv_obj_get_child(ui.latest,0),BR(ai_latest));
    if(ui.retry)text_update(lv_obj_get_child(ui.retry,0),BR(retry));
    if(view.count && (view.status==BOOK_AI_FAILED || view.status==BOOK_AI_STOPPED))lv_obj_remove_flag(ui.retry,LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(ui.retry,LV_OBJ_FLAG_HIDDEN);
    const char *status=view.status==BOOK_AI_WAITING?BR(ai_wait):view.status==BOOK_AI_STREAMING?BR(ai_stream):view.status==BOOK_AI_STOPPED?BR(ai_stopped):"";
    char error[200];
    if(view.status==BOOK_AI_FAILED){
        if(view.http>0)snprintf(error,sizeof(error),"%s · %s (HTTP %d)",BR(ai_failed),ai_error_text(view.error),view.http);
        else snprintf(error,sizeof(error),"%s · %s",BR(ai_failed),ai_error_text(view.error));
        status=error;
    }
    else if(view.speech_error!=EPD_SPEECH_OK && view.speech_error!=EPD_SPEECH_CANCELLED){
        snprintf(error,sizeof(error),"%s · %s",BR(ai_speech_error),speech_error_text(view.speech_error));
        status=error;
    }
    text_update(ui.state,status);

    lv_obj_update_layout(ui.body);
    ui.rebuilding = false;
    if (follow && ui.count)
    {
        scroll_to_latest();
    }
    else
    {
        ui.scrolling_programmatically = true;
        lv_obj_scroll_to_y(ui.body, old_scroll, LV_ANIM_OFF);
        ui.scrolling_programmatically = false;
        update_latest_visibility();
    }
    ui.revision = view.revision;
    ui.locale_revision = locale_rev;
    ui.last_status = view.status;
    ui.last_auto_read = view.auto_read;
    ui.last_authorized = view.authorized;
    ui.force = false;
    ui.last_update = lv_tick_get();
}
void books_ai_ui_close(void)
{
    if(!ui.root)return;
    if(ui.scroll_anim_active){
        ui.scroll_anim_active=false;
        epd_app_animation_end(current ? current->screen : NULL);
    }
    if(ui.input)books_ai_draft(lv_textarea_get_text(ui.input));
    books_ai_cancel();epd_app_free(ui.scratch);epd_app_free(ui.page_text);memset(&ui,0,sizeof(ui));
}
bool books_ai_ui_back(void)
{
    if(ui.keyboard && !lv_obj_has_flag(ui.keyboard,LV_OBJ_FLAG_HIDDEN)){
        books_ai_draft(lv_textarea_get_text(ui.input));keyboard_layout(false);return true;
    }
    return false;
}
bool books_ai_ui_action(int target)
{
    if(!ui.root || target>AI_SEND || target<AI_LATEST)return false;
    book_ai_view_t view;books_ai_view(&view);
    if(target==AI_SEND){if(view.busy)books_ai_cancel();else send_text(NULL);}
    else if(target==AI_STOP)books_ai_cancel();
    else if(target==AI_READ)books_ai_auto_read(!view.auto_read);
    else if(target==AI_SERVICE){if(!view.busy)books_ai_select_service();}
    else if(target==AI_CONTEXT){
        ui.expanded=!ui.expanded;
        if(ui.expanded)ui.following=false;
        ui.force=true;
        books_ai_ui_process();
        if(ui.expanded && ui.body){
            ui.scrolling_programmatically=true;
            lv_obj_scroll_to_y(ui.body,0,LV_ANIM_OFF);
            ui.scrolling_programmatically=false;
            update_latest_visibility();
        }
    }
    else if(target==AI_VOICE && !view.busy){keyboard_layout(true);if(ui.keyboard)epd_keyboard_open_voice(ui.keyboard);}
    else if(target==AI_SUMMARY)send_text(BR(ai_summary));
    else if(target==AI_CHARACTER)send_text(BR(ai_character));
    else if(target==AI_BACKGROUND)send_text(BR(ai_background));
    else if(target==AI_RETRY){if(books_ai_retry()){ui.following=true;ui.force=true;books_ai_ui_process();}}
    else if(target==AI_LATEST){scroll_to_latest();}
    return true;
}
