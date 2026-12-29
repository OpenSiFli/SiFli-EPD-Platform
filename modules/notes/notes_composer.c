#include "notes_composer.h"
#include "platform/epd_app.h"
#ifndef NOTES_HOST
#include "platform/epd_locale.h"
#endif
#include <string.h>
#include <stdio.h>

static const char *composer_tr(const char *zh,const char *en)
{
    const char *loc=epd_locale_get();
    return (loc&&!strcmp(loc,"en_us"))?en:zh;
}

#ifndef NOTES_HOST
#define VSCROLL_RING_WORDS   32u    /* 32 * 64 = 2048 px ring height (> 1216 px screen) */
#define VSCROLL_RING_PX      (VSCROLL_RING_WORDS * 64u)
#define VSCROLL_RING_MASK    (VSCROLL_RING_PX - 1u)
#define VSCROLL_PAD_PX       128
#define VSCROLL_INIT_PAD_PX  96
#define VSCROLL_MARGIN_PX    32
#define VSCROLL_TICK_MS      12u    /* 83.3 Hz timer matching 85.4 Hz Ring-LUT subframe */
#define VSCROLL_DRAG_TICK_MS 11u    /* 1 frame per 11.7 ms subframe */
#define VSCROLL_DRAG_POLL_MS 4u     /* Low-jitter wakeup when deferred past touch FIFO drain */
#define VSCROLL_KEEPALIVE_MS 450u   /* Warm pipe window for rapid consecutive flicks */
#define VSCROLL_DRAG_THRESH  6      /* Instant 6 px drag takeover before LVGL 10 px limit */
#endif

typedef struct { uint32_t block, begin, end; int32_t x, y, width, height; bool insertion; } text_line_t;
struct notes_composer {
    lv_obj_t *viewport, *canvas, *input;
    note_t *note;
    text_line_t *lines;
    size_t count, capacity;
    notes_compose_cb callback;
    void *user;
    notes_caret_t caret;
    uint32_t anchor, pressed_block;
    lv_point_t pressed;
    bool editable, selecting, moved, updating, hide_completed;
    int width, content_height;
#ifndef NOTES_HOST
    /* 85.4 Hz direct-pipe 1-bit ring-buffer vertical scroll engine */
    uint64_t *vs_bits;
    uint8_t *vs_glyph_buf;
    lv_timer_t *vs_timer;
    lv_obj_t *vs_screen;
    int32_t vs_vx, vs_vy, vs_vw, vs_vh;
    int32_t vs_max_scroll;
    int32_t vs_scroll_y;
    int32_t vs_scroll_fp;
    int32_t vs_vel_fp;
    int32_t vs_win_top, vs_win_bot;
    int32_t vs_start_scroll;
    int32_t vs_last_py;
    uint32_t vs_last_tick;
    uint32_t vs_commit_tick;
    uint32_t vs_idle_since;
    uint32_t vs_retire_tick;
    bool vs_active, vs_dragging, vs_coasting, vs_dirty_scroll, vs_suppress_click;
#endif
};
/* The hidden textarea stores text and cursor positions; the canvas owns layout. */
static bool input_metrics(const lv_font_t *font,lv_font_glyph_dsc_t *glyph,uint32_t c,uint32_t next)
{
    (void)font;(void)c;(void)next;glyph->adv_w=1;return true;
}
static const lv_font_t input_font={.get_glyph_dsc=input_metrics,.line_height=1,.kerning=LV_FONT_KERNING_NONE};
static size_t next_char(const char *s,size_t at)
{ if(!s[at])return at; ++at;while(((unsigned char)s[at]&0xc0)==0x80)++at;return at; }
static uint32_t codepoint(const char *s,size_t at)
{
    const unsigned char *p=(const unsigned char*)s+at;uint32_t c=*p++;
    if(c<128)return c;unsigned n=c<224?1:c<240?2:3;c&=(1u<<(6-n))-1;
    while(n--)c=(c<<6)|(*p++&63);return c;
}
static uint32_t characters(const char *s,size_t bytes)
{uint32_t n=0;for(size_t p=0;p<bytes&&s[p];p=next_char(s,p))++n;return n;}
static unsigned flags_at(const note_block_t *b,size_t at)
{for(size_t i=0;i<b->span_count;i++)if(b->spans[i].start<=at&&at<b->spans[i].end)return b->spans[i].style;return 0;}
static const lv_font_t *font_at(const note_block_t *b,size_t at)
{return epd_app_font_style(b->kind==NOTE_HEADING?EPD_FONT_TITLE:EPD_FONT_BODY,flags_at(b,at)|(b->kind==NOTE_HEADING?NOTE_BOLD:0));}
static const lv_font_t *font_for_style(const note_block_t *b,unsigned style)
{return epd_app_font_style(b->kind==NOTE_HEADING?EPD_FONT_TITLE:EPD_FONT_BODY,style|(b->kind==NOTE_HEADING?NOTE_BOLD:0));}
static int advance(const lv_font_t *font,uint32_t c)
{lv_font_glyph_dsc_t g;return lv_font_get_glyph_dsc(font,&g,c,0)?g.adv_w:font->line_height/2;}
static bool attachment(const note_block_t *b)
{return b->kind==NOTE_IMAGE||b->kind==NOTE_AUDIO||b->kind==NOTE_RULE;}

#ifndef NOTES_HOST
static void vscroll_stop(notes_composer_t *e,bool sync_lvgl);
#endif

static bool reserve_lines(notes_composer_t *e,size_t count)
{
    if(count>e->capacity){size_t cap=e->capacity?e->capacity:64;while(cap<count)cap*=2;
        void *p=note_alloc(cap*sizeof(*e->lines));if(!p)return false;
        if(e->count)memcpy(p,e->lines,e->count*sizeof(*e->lines));note_free(e->lines);e->lines=p;e->capacity=cap;}
    return true;
}
static bool add_line(notes_composer_t *e,text_line_t line)
{
    if(!reserve_lines(e,e->count+1))return false;
    e->lines[e->count++]=line;return true;
}
static bool layout_text(notes_composer_t *e,size_t block,size_t begin,int *y)
{
    note_block_t *b=e->note->blocks+block;
    int x=b->kind==NOTE_TASK?epd_ui_px(48):b->kind==NOTE_QUOTE?epd_ui_px(24):0;
    size_t p=begin;int used=0;
    unsigned cur_style=flags_at(b,p);
    const lv_font_t *cur_font=font_for_style(b,cur_style);
    int height=cur_font->line_height;
    for(;;){
        uint32_t c=codepoint(b->text,p);
        unsigned st=b->span_count?flags_at(b,p):0u;
        if(st!=cur_style){cur_style=st;cur_font=font_for_style(b,st);}
        int w=c=='\n'||!c?0:advance(cur_font,c);
        if(!c||c=='\n'||(used&&used+w>e->width-x)){
            if(!add_line(e,(text_line_t){(uint32_t)block,(uint32_t)begin,(uint32_t)p,x,*y,used,height}))return false;
            *y+=height+epd_ui_px(8);if(!c)break;if(c=='\n')p=next_char(b->text,p);begin=p;used=0;
            cur_style=b->span_count?flags_at(b,p):0u;cur_font=font_for_style(b,cur_style);height=cur_font->line_height;continue;
        }
        used+=w;if(cur_font->line_height>height)height=cur_font->line_height;p=next_char(b->text,p);
    }
    *y+=epd_ui_px(b->kind==NOTE_TASK?14:24);
    return true;
}
static void layout(notes_composer_t *e)
{
#ifndef NOTES_HOST
    vscroll_stop(e,true);
#endif
    e->count=0;int y=0;
    for(size_t i=0;i<e->note->count;i++){
        note_block_t *b=e->note->blocks+i;
        if(e->hide_completed&&b->kind==NOTE_TASK&&b->checked)continue;
        if(attachment(b)){
            if(!i||attachment(e->note->blocks+i-1)){int h=epd_ui_px(64);if(!add_line(e,(text_line_t){(uint32_t)i,0,0,0,y,e->width,h,true}))break;y+=h;}
            int h=epd_ui_px(b->kind==NOTE_RULE?32:112);if(!add_line(e,(text_line_t){(uint32_t)i,0,0,0,y,e->width,h}))break;y+=h+epd_ui_px(24);continue;}
        if(!layout_text(e,i,0,&y))goto done;
    }
    if(e->note->count&&attachment(e->note->blocks+e->note->count-1)){
        int h=epd_ui_px(64);add_line(e,(text_line_t){(uint32_t)e->note->count,0,0,0,y,e->width,h,true});y+=h;
    }
done:
    e->content_height=y;
    lv_obj_set_height(e->canvas,LV_MAX(y+epd_ui_px(70),lv_obj_get_height(e->viewport)));
    lv_obj_invalidate(e->canvas);
}
static size_t edit_prefix(notes_composer_t *e,const char *text)
{
    note_block_t *b=note_find(e->note,e->caret.block);size_t p=0;
    if(!b)return 0;
    while(b->text[p]&&b->text[p]==text[p])++p;
    while(p&&((unsigned char)b->text[p]&0xc0)==0x80)--p;
    return p;
}
static void layout_edit(notes_composer_t *e,size_t prefix)
{
#ifndef NOTES_HOST
    vscroll_stop(e,true);
#endif
    note_block_t *b=note_find(e->note,e->caret.block);
    if(!b||attachment(b)){layout(e);return;}
    size_t block=(size_t)(b-e->note->blocks),first=0,end;
    while(first<e->count&&(e->lines[first].block!=block||e->lines[first].insertion))++first;
    if(first==e->count){layout(e);return;}
    end=first;while(end<e->count&&e->lines[end].block==block&&!e->lines[end].insertion)++end;
    size_t start=first;
    while(start+1<end&&e->lines[start].end<prefix)++start;
    /* A deletion at a wrap boundary can pull text onto the previous line. */
    if(start>first)--start;
    int top=e->lines[start].y,y=top;
    text_line_t *last=e->lines+end-1;
    int old_bottom=last->y+last->height+epd_ui_px(8)+epd_ui_px(b->kind==NOTE_TASK?14:24);
    notes_composer_t changed={.note=e->note,.width=e->width};
    if(!layout_text(&changed,block,e->lines[start].begin,&y)||
       !reserve_lines(e,e->count-(end-start)+changed.count)){
        note_free(changed.lines);layout(e);return;
    }
    size_t tail=e->count-end,new_end=start+changed.count;
    memmove(e->lines+new_end,e->lines+end,tail*sizeof(*e->lines));
    memcpy(e->lines+start,changed.lines,changed.count*sizeof(*e->lines));
    note_free(changed.lines);
    int delta=y-old_bottom;e->count=new_end+tail;
    for(size_t i=new_end;i<e->count;++i)e->lines[i].y+=delta;
    e->content_height+=delta;
    lv_obj_set_height(e->canvas,LV_MAX(e->content_height+epd_ui_px(70),lv_obj_get_height(e->viewport)));
    lv_area_t dirty;lv_obj_get_coords(e->canvas,&dirty);
    if(!delta)dirty.y2=dirty.y1+y+epd_ui_px(12);
    dirty.y1+=top;
    lv_obj_invalidate_area(e->canvas,&dirty);
}
static void rect(lv_layer_t *layer,int x,int y,int w,int h,unsigned color,int radius,int border)
{
    lv_draw_rect_dsc_t d;lv_draw_rect_dsc_init(&d);d.bg_color=lv_color_hex(color);d.bg_opa=255;d.radius=radius;
    d.border_width=border;d.border_color=lv_color_hex(0x666666);d.border_opa=255;
    lv_area_t a={x,y,x+w-1,y+h-1};lv_draw_rect(layer,&d,&a);
}
static void text(lv_layer_t *layer,const char *s,int x,int y,int w,int h,const lv_font_t *font,unsigned color)
{
    lv_draw_label_dsc_t d;lv_draw_label_dsc_init(&d);d.text=s;d.text_local=true;d.font=font;d.color=lv_color_hex(color);d.opa=255;
    lv_area_t a={x,y,x+w-1,y+h-1};lv_draw_label(layer,&d,&a);
}
static void text_run(lv_layer_t *layer,const char *s,size_t len,int x,int y,int w,int h,const lv_font_t *font,unsigned color)
{
    if(!len)return;
    char buf[256];
    if(len>=sizeof(buf))len=sizeof(buf)-1;
    memcpy(buf,s,len);buf[len]=0;
    lv_draw_label_dsc_t d;lv_draw_label_dsc_init(&d);d.text=buf;d.text_local=true;d.font=font;d.color=lv_color_hex(color);d.opa=255;
    d.flag=LV_TEXT_FLAG_EXPAND;
    lv_area_t a={x,y,x+w-1,y+h-1};lv_draw_label(layer,&d,&a);
}
static void draw(lv_event_t *event)
{
    notes_composer_t *e=lv_event_get_user_data(event);lv_layer_t *layer=lv_event_get_layer(event);lv_area_t area,visible;
    lv_obj_get_coords(e->canvas,&area);lv_obj_get_coords(e->viewport,&visible);
    visible.x1=LV_MAX(visible.x1,layer->_clip_area.x1);visible.y1=LV_MAX(visible.y1,layer->_clip_area.y1);
    visible.x2=LV_MIN(visible.x2,layer->_clip_area.x2);visible.y2=LV_MIN(visible.y2,layer->_clip_area.y2);
    if(visible.x1>visible.x2||visible.y1>visible.y2)return;
    for(size_t i=0;i<e->count;i++){
        text_line_t *line=e->lines+i;int y=area.y1+line->y;if(y>visible.y2)break;if(y+line->height+epd_ui_px(12)<visible.y1)continue;
        int x=area.x1+line->x;
        if(line->insertion){text(layer,composer_tr("添加文字","Add text"),x+4,y+epd_ui_px(12),e->width,line->height,epd_app_font_role(EPD_FONT_BODY),0x5a5a5a);continue;}
        note_block_t *b=e->note->blocks+line->block;
        if(attachment(b)){
            if(b->kind==NOTE_RULE){rect(layer,x,y+epd_ui_px(14),e->width,1,0x666666,0,0);continue;}
            rect(layer,x,y,e->width,line->height,0xffffff,epd_ui_px(18),1);
            if(b->kind==NOTE_AUDIO){int height=epd_ui_px(30);for(int row=0;row<height;++row){int width=(height/2-LV_ABS(row-height/2))*4/3+1;rect(layer,x+epd_ui_px(28),y+epd_ui_px(40)+row,width,1,0x333333,0,0);}}
            else text(layer,"+",x+epd_ui_px(24),y+epd_ui_px(34),epd_ui_px(40),epd_ui_px(48),epd_app_font_role(EPD_FONT_TITLE),0x222222);
            text(layer,b->text,x+epd_ui_px(82),y+epd_ui_px(18),e->width-epd_ui_px(100),epd_ui_px(40),epd_app_font_role(EPD_FONT_BODY),0x222222);
            char detail[80];
            if(b->kind==NOTE_AUDIO){
                unsigned marks=(unsigned)b->mark_count;
                snprintf(detail,sizeof(detail),
                    marks==1?composer_tr("%02lu:%02lu  ·  %u 个标记","%02lu:%02lu  ·  %u marker"):
                             composer_tr("%02lu:%02lu  ·  %u 个标记","%02lu:%02lu  ·  %u markers"),
                    (unsigned long)(b->milliseconds/60000),(unsigned long)(b->milliseconds/1000%60),marks);
            }else{
                snprintf(detail,sizeof(detail),"%s",composer_tr("图片附件","Image attachment"));
            }
            text(layer,detail,x+epd_ui_px(82),y+epd_ui_px(64),e->width-epd_ui_px(100),epd_ui_px(36),epd_app_font_role(EPD_FONT_SMALL),0x505050);continue;
        }
        if(!line->begin&&b->kind==NOTE_TASK){int n=epd_ui_px(30);rect(layer,area.x1,y+3,n,n,b->checked?0x444444:0xffffff,epd_ui_px(6),1);
            if(b->checked)text(layer,"✓",area.x1+2,y,n,n,epd_app_font_role(EPD_FONT_SMALL),0xffffff);}
        if(b->kind==NOTE_QUOTE)rect(layer,area.x1,y,epd_ui_px(3),line->height+epd_ui_px(8),0x666666,0,0);
        uint32_t a=e->caret.start,z=e->caret.end;if(a>z){uint32_t t=a;a=z;z=t;}
        bool active=e->editable&&b->id==e->caret.block;
        unsigned base_color=b->checked&&b->kind==NOTE_TASK?0x666666:b->kind==NOTE_QUOTE?0x555555:0x222222;
        bool has_caret=false,has_sel_a=false,has_sel_z=false;
        int caret_x=0,sel_a_x=0,sel_z_x=0;
        /* Batch contiguous characters sharing (style, selected) into one lv_draw_label
         * call (~20x faster than per-character lv_draw_label while pixel-identical
         * since all platform fonts use LV_FONT_KERNING_NONE). */
        for(size_t p=line->begin;p<line->end;){
            unsigned run_style=b->span_count?flags_at(b,p):0u;
            const lv_font_t *run_font=font_for_style(b,run_style);
            bool run_sel=active&&p>=a&&p<z;
            size_t run_start=p;
            int run_x=x,run_w=0;
            while(p<line->end){
                unsigned st=b->span_count?flags_at(b,p):0u;
                bool sel=active&&p>=a&&p<z;
                if(st!=run_style||sel!=run_sel)break;
                size_t end=next_char(b->text,p);
                if(end-run_start>248u&&p>run_start)break;
                if(active&&a!=z&&p==a){has_sel_a=true;sel_a_x=x;}
                if(active&&a==z&&p==e->caret.cursor){has_caret=true;caret_x=x;}
                int w=advance(run_font,codepoint(b->text,p));
                run_w+=w;x+=w;p=end;
                if(active&&a!=z&&p==z){has_sel_z=true;sel_z_x=x;}
            }
            if(run_sel)rect(layer,run_x,y,run_w,line->height,0x555555,0,0);
            text_run(layer,b->text+run_start,p-run_start,run_x,y,run_w+epd_ui_px(16),line->height+4,run_font,run_sel?0xffffff:base_color);
        }
        if(has_sel_a){rect(layer,sel_a_x,y,2,line->height,0x444444,0,0);rect(layer,sel_a_x-4,y+line->height-1,10,10,0x444444,5,0);}
        if(has_sel_z){rect(layer,sel_z_x,y,2,line->height,0x444444,0,0);rect(layer,sel_z_x-4,y+line->height-1,10,10,0x444444,5,0);}
        if(has_caret)rect(layer,caret_x,y,2,line->height,0x333333,0,0);
        if(active&&a==z&&e->caret.cursor==line->end)
            rect(layer,x,y,2,line->height,0x333333,0,0);
        if(!*b->text)text(layer,e->note->count==1?composer_tr("开始书写","Start writing"):composer_tr("添加文字","Add text"),x+4,y,e->width,epd_ui_px(44),epd_app_font_role(EPD_FONT_BODY),0x5a5a5a);
    }
}

#ifndef NOTES_HOST
/* ============================================================================
 * 85.4 Hz Direct-Pipe 1-Bit Ring-Buffer Vertical Scroll Engine (Portrait)
 * ============================================================================
 * Renders document blocks pixel-identically into a transient 2048-px column-major
 * 1-bit ring buffer (strip_bits: vw * 32 uint64_t) and streams directly into the
 * 85.4 Hz Ring-LUT hardware pipeline via epd_app_direct_pipe_vscroll().
 * - Zero LVGL/EPIC redraw overhead during finger drag & inertial coasting (~4-6 ms/f)
 * - 20B/20W zero-DC drive: instant 1:1 tracking, zero ghosting, zero post-stop flash
 * - Silent LVGL scroll_y sync on stop so hit-testing & caret remain 100% consistent
 */

static inline void vs_set_px(notes_composer_t *e,int32_t x,int32_t wy,bool white)
{
    if((uint32_t)x>=(uint32_t)e->vs_vw)return;
    uint32_t ry=(uint32_t)wy&VSCROLL_RING_MASK;
    uint64_t *w=e->vs_bits+(size_t)x*VSCROLL_RING_WORDS+(ry>>6);
    uint64_t bit=1ull<<(ry&63u);
    if(white)*w|=bit;
    else *w&=~bit;
}

static void vs_clear_rows(notes_composer_t *e,int32_t y0,int32_t y1)
{
    if(y0>=y1||!e->vs_bits)return;
    if(y1-y0>=(int32_t)VSCROLL_RING_PX){
        memset(e->vs_bits,0xff,(size_t)e->vs_vw*VSCROLL_RING_WORDS*sizeof(uint64_t));
        return;
    }
    uint64_t masks[VSCROLL_RING_WORDS]={0};
    for(int32_t y=y0;y<y1;){
        uint32_t ry=(uint32_t)y&VSCROLL_RING_MASK;
        uint32_t rw=ry>>6;
        uint32_t b0=ry&63u;
        uint32_t span=64u-b0;
        if((int32_t)span>y1-y)span=(uint32_t)(y1-y);
        uint64_t m=(span==64u)?~0ull:(((1ull<<span)-1ull)<<b0);
        masks[rw]|=m;
        y+=(int32_t)span;
    }
    for(int32_t x=0;x<e->vs_vw;++x){
        uint64_t *col=e->vs_bits+(size_t)x*VSCROLL_RING_WORDS;
        for(uint32_t rw=0;rw<VSCROLL_RING_WORDS;++rw)
            if(masks[rw])col[rw]|=masks[rw];
    }
}

static void vs_fill_rect(notes_composer_t *e,int32_t x,int32_t y,int32_t w,int32_t h,
                         bool white,int32_t clip_y0,int32_t clip_y1)
{
    int32_t x0=LV_MAX(0,x),x1=LV_MIN(e->vs_vw,x+w);
    int32_t y0=LV_MAX(clip_y0,y),y1=LV_MIN(clip_y1,y+h);
    if(x0>=x1||y0>=y1)return;
    uint64_t masks[VSCROLL_RING_WORDS]={0};
    for(int32_t wy=y0;wy<y1;){
        uint32_t ry=(uint32_t)wy&VSCROLL_RING_MASK;
        uint32_t rw=ry>>6;
        uint32_t b0=ry&63u;
        uint32_t span=64u-b0;
        if((int32_t)span>y1-wy)span=(uint32_t)(y1-wy);
        uint64_t m=(span==64u)?~0ull:(((1ull<<span)-1ull)<<b0);
        masks[rw]|=m;
        wy+=(int32_t)span;
    }
    if(white){
        for(int32_t cx=x0;cx<x1;++cx){
            uint64_t *col=e->vs_bits+(size_t)cx*VSCROLL_RING_WORDS;
            for(uint32_t rw=0;rw<VSCROLL_RING_WORDS;++rw)
                if(masks[rw])col[rw]|=masks[rw];
        }
    }else{
        for(int32_t cx=x0;cx<x1;++cx){
            uint64_t *col=e->vs_bits+(size_t)cx*VSCROLL_RING_WORDS;
            for(uint32_t rw=0;rw<VSCROLL_RING_WORDS;++rw)
                if(masks[rw])col[rw]&=~masks[rw];
        }
    }
}

static void vs_draw_box(notes_composer_t *e,int32_t x,int32_t y,int32_t w,int32_t h,
                        int32_t radius,bool fill_white,bool border,int32_t clip_y0,int32_t clip_y1)
{
    if(w<=0||h<=0)return;
    if(y+h<=clip_y0||y>=clip_y1)return;
    if(radius<=0){
        vs_fill_rect(e,x,y,w,h,fill_white,clip_y0,clip_y1);
        if(border){
            vs_fill_rect(e,x,y,w,1,false,clip_y0,clip_y1);
            vs_fill_rect(e,x,y+h-1,w,1,false,clip_y0,clip_y1);
            vs_fill_rect(e,x,y,1,h,false,clip_y0,clip_y1);
            vs_fill_rect(e,x+w-1,y,1,h,false,clip_y0,clip_y1);
        }
        return;
    }
    if(radius>w/2)radius=w/2;
    if(radius>h/2)radius=h/2;
    int32_t r2=radius*radius;
    int32_t y0=LV_MAX(clip_y0,y),y1=LV_MIN(clip_y1,y+h);
    for(int32_t wy=y0;wy<y1;++wy){
        int32_t dy=0;
        if(wy<y+radius)dy=(y+radius)-wy;
        else if(wy>=y+h-radius)dy=wy-(y+h-1-radius);
        int32_t inset=0;
        if(dy>0){
            int32_t rem=r2-dy*dy;
            int32_t dx=0;
            while((dx+1)*(dx+1)<=rem)++dx;
            inset=radius-dx;
        }
        int32_t lx0=x+inset,lx1=x+w-inset;
        if(!fill_white)vs_fill_rect(e,lx0,wy,lx1-lx0,1,false,clip_y0,clip_y1);
        if(border){
            if(wy==y||wy==y+h-1){
                vs_fill_rect(e,lx0,wy,lx1-lx0,1,false,clip_y0,clip_y1);
            }else{
                vs_set_px(e,lx0,wy,false);
                if(lx1-1>lx0)vs_set_px(e,lx1-1,wy,false);
                if(dy>0&&inset>0){
                    /* Close diagonal rounded corner steps cleanly */
                    int32_t pdy=(wy<y+radius)?((y+radius)-(wy+1)):((wy-1)-(y+h-1-radius));
                    int32_t prem=r2-pdy*pdy,pdx=0;
                    if(pdy>0){while((pdx+1)*(pdx+1)<=prem)++pdx;}
                    else pdx=radius;
                    int32_t pinset=radius-pdx;
                    for(int32_t k=pinset;k<inset;++k){
                        vs_set_px(e,x+k,wy,false);
                        vs_set_px(e,x+w-1-k,wy,false);
                    }
                }
            }
        }
    }
}

static int32_t vs_draw_glyph(notes_composer_t *e,const lv_font_t *font,uint32_t code,
                             int32_t pen_x,int32_t line_y,bool ink_white,uint8_t thresh,
                             int32_t clip_y0,int32_t clip_y1)
{
    lv_font_glyph_dsc_t g;
    if(!lv_font_get_glyph_dsc(font,&g,code,0))return font->line_height/2;
    if(g.box_w==0||g.box_h==0)return (int32_t)g.adv_w;
    int32_t gx0=pen_x+g.ofs_x;
    int32_t gy0=line_y+(int32_t)font->line_height-(int32_t)font->base_line-(int32_t)g.box_h-g.ofs_y;
    if(gy0+(int32_t)g.box_h<=clip_y0||gy0>=clip_y1||gx0+(int32_t)g.box_w<=0||gx0>=e->vs_vw)
        return (int32_t)g.adv_w;

    lv_draw_buf_t scratch={0};
    lv_draw_buf_t *scratch_p=NULL;
    uint32_t sc_stride=LV_ROUND_UP((uint32_t)g.box_w,LV_DRAW_BUF_STRIDE_ALIGN);
    if(e->vs_glyph_buf&&sc_stride*(uint32_t)g.box_h<=4096u){
        scratch.header.magic=LV_IMAGE_HEADER_MAGIC;
        scratch.header.cf=LV_COLOR_FORMAT_A8;
        scratch.header.w=g.box_w;
        scratch.header.h=g.box_h;
        scratch.header.stride=sc_stride;
        scratch.data_size=4096u;
        scratch.data=e->vs_glyph_buf;
        scratch_p=&scratch;
    }
    const lv_draw_buf_t *bmp=(const lv_draw_buf_t *)lv_font_get_glyph_bitmap(&g,scratch_p);
    if(bmp&&bmp->data){
        int32_t r0=LV_MAX(0,clip_y0-gy0),r1=LV_MIN((int32_t)g.box_h,clip_y1-gy0);
        int32_t c0=LV_MAX(0,-gx0),c1=LV_MIN((int32_t)g.box_w,e->vs_vw-gx0);
        uint32_t stride=bmp->header.stride?bmp->header.stride:g.box_w;
        uint8_t cf=bmp->header.cf;
        bool is_a8=(bmp==&scratch)||(cf==LV_COLOR_FORMAT_A8)||(cf==0&&g.format==LV_FONT_GLYPH_FORMAT_A8);
        bool is_a4=(!is_a8)&&((cf==LV_COLOR_FORMAT_A4)||(cf==0&&g.format==LV_FONT_GLYPH_FORMAT_A4));
        if(r1>r0&&c1>c0&&(r1-r0)<=64){
            int32_t y_start=gy0+r0;
            uint32_t rw0=((uint32_t)y_start>>6)&(VSCROLL_RING_WORDS-1u);
            uint32_t rw1=(rw0+1u)&(VSCROLL_RING_WORDS-1u);
            uint32_t b_start=(uint32_t)y_start&63u;
            int32_t r_mid=LV_MIN(r1,r0+32);
            for(int32_t c=c0;c<c1;++c){
                uint32_t lo32=0u,hi32=0u;
                if(is_a8){
                    const uint8_t *col_src=bmp->data+(size_t)r0*stride+(size_t)c;
                    uint32_t bit=1u;
                    for(int32_t r=r0;r<r_mid;++r,col_src+=stride,bit<<=1)
                        if(*col_src>=thresh)lo32|=bit;
                    bit=1u;
                    for(int32_t r=r_mid;r<r1;++r,col_src+=stride,bit<<=1)
                        if(*col_src>=thresh)hi32|=bit;
                }else if(is_a4){
                    uint32_t byte_c=(uint32_t)c>>1;
                    uint32_t shift=(c&1)?0u:4u;
                    const uint8_t *col_src=bmp->data+(size_t)r0*stride+byte_c;
                    uint32_t bit=1u;
                    for(int32_t r=r0;r<r_mid;++r,col_src+=stride,bit<<=1)
                        if((uint8_t)(((*col_src>>shift)&0xfu)*17u)>=thresh)lo32|=bit;
                    bit=1u;
                    for(int32_t r=r_mid;r<r1;++r,col_src+=stride,bit<<=1)
                        if((uint8_t)(((*col_src>>shift)&0xfu)*17u)>=thresh)hi32|=bit;
                }else{
                    uint32_t byte_c=(uint32_t)c>>3;
                    uint8_t bit_m=(uint8_t)(0x80u>>(c&7));
                    const uint8_t *col_src=bmp->data+(size_t)r0*stride+byte_c;
                    uint32_t bit=1u;
                    for(int32_t r=r0;r<r_mid;++r,col_src+=stride,bit<<=1)
                        if(*col_src&bit_m)lo32|=bit;
                    bit=1u;
                    for(int32_t r=r_mid;r<r1;++r,col_src+=stride,bit<<=1)
                        if(*col_src&bit_m)hi32|=bit;
                }
                if(lo32||hi32){
                    uint64_t raw=(uint64_t)lo32|((uint64_t)hi32<<32);
                    uint64_t m0=raw<<b_start;
                    uint64_t m1=b_start?(raw>>(64u-b_start)):0ull;
                    uint64_t *dst=e->vs_bits+(size_t)(gx0+c)*VSCROLL_RING_WORDS;
                    if(ink_white){if(m0)dst[rw0]|=m0;if(m1)dst[rw1]|=m1;}
                    else         {if(m0)dst[rw0]&=~m0;if(m1)dst[rw1]&=~m1;}
                }
            }
        }else if(r1>r0&&c1>c0){
            for(int32_t r=r0;r<r1;++r){
                const uint8_t *src=bmp->data+(size_t)r*stride;
                int32_t wy=gy0+r;
                for(int32_t c=c0;c<c1;++c){
                    uint8_t a=is_a8?src[c]:is_a4?(uint8_t)(((src[c>>1]>>((c&1)?0u:4u))&0xfu)*17u):
                              ((src[c>>3]&(0x80u>>(c&7)))?255u:0u);
                    if(a>=thresh)vs_set_px(e,gx0+c,wy,ink_white);
                }
            }
        }
    }
    lv_font_glyph_release_draw_data(&g);
    return (int32_t)g.adv_w;
}

static void vs_draw_str(notes_composer_t *e,const char *s,int32_t x,int32_t y,int32_t max_w,
                        const lv_font_t *font,bool ink_white,uint8_t thresh,
                        int32_t clip_y0,int32_t clip_y1)
{
    int32_t pen_x=x,limit=x+max_w;
    for(size_t p=0;s[p];p=next_char(s,p)){
        uint32_t c=codepoint(s,p);
        int32_t adv=vs_draw_glyph(e,font,c,pen_x,y,ink_white,thresh,clip_y0,clip_y1);
        pen_x+=adv;
        if(pen_x>=limit)break;
    }
}

static void vscroll_rasterize_range(notes_composer_t *e,int32_t y_from,int32_t y_to)
{
    if(y_from>=y_to||!e->vs_bits)return;
    vs_clear_rows(e,y_from,y_to);
    if(!e->count)return;

    /* Binary search first line whose bottom reaches y_from */
    size_t lo=0,hi=e->count;
    int32_t pad_h=epd_ui_px(16);
    while(lo<hi){
        size_t mid=lo+(hi-lo)/2u;
        if(e->lines[mid].y+e->lines[mid].height+pad_h<y_from)lo=mid+1u;
        else hi=mid;
    }
    if(lo>0u)--lo;

    for(size_t i=lo;i<e->count;++i){
        text_line_t *line=e->lines+i;
        int32_t y=line->y;
        if(y>=y_to)break;
        if(y+line->height+pad_h<=y_from)continue;
        int32_t x=line->x;
        if(line->insertion){
            vs_draw_str(e,composer_tr("添加文字","Add text"),x+4,y+epd_ui_px(12),e->width,
                        epd_app_font_role(EPD_FONT_BODY),false,168u,y_from,y_to);
            continue;
        }
        note_block_t *b=e->note->blocks+line->block;
        if(attachment(b)){
            if(b->kind==NOTE_RULE){
                vs_fill_rect(e,x,y+epd_ui_px(14),e->width,1,false,y_from,y_to);
                continue;
            }
            vs_draw_box(e,x,y,e->width,line->height,epd_ui_px(18),true,true,y_from,y_to);
            if(b->kind==NOTE_AUDIO){
                int32_t h=epd_ui_px(30);
                for(int32_t row=0;row<h;++row){
                    int32_t w=(h/2-LV_ABS(row-h/2))*4/3+1;
                    vs_fill_rect(e,x+epd_ui_px(28),y+epd_ui_px(40)+row,w,1,false,y_from,y_to);
                }
            }else{
                vs_draw_str(e,"+",x+epd_ui_px(24),y+epd_ui_px(34),epd_ui_px(40),
                            epd_app_font_role(EPD_FONT_TITLE),false,148u,y_from,y_to);
            }
            vs_draw_str(e,b->text,x+epd_ui_px(82),y+epd_ui_px(18),e->width-epd_ui_px(100),
                        epd_app_font_role(EPD_FONT_BODY),false,148u,y_from,y_to);
            char detail[80];
            if(b->kind==NOTE_AUDIO){
                unsigned marks=(unsigned)b->mark_count;
                snprintf(detail,sizeof(detail),
                    marks==1?composer_tr("%02lu:%02lu  ·  %u 个标记","%02lu:%02lu  ·  %u marker"):
                             composer_tr("%02lu:%02lu  ·  %u 个标记","%02lu:%02lu  ·  %u markers"),
                    (unsigned long)(b->milliseconds/60000),(unsigned long)(b->milliseconds/1000%60),marks);
            }else{
                snprintf(detail,sizeof(detail),"%s",composer_tr("图片附件","Image attachment"));
            }
            vs_draw_str(e,detail,x+epd_ui_px(82),y+epd_ui_px(64),e->width-epd_ui_px(100),
                        epd_app_font_role(EPD_FONT_SMALL),false,164u,y_from,y_to);
            continue;
        }
        if(!line->begin&&b->kind==NOTE_TASK){
            int32_t n=epd_ui_px(30);
            vs_draw_box(e,0,y+3,n,n,epd_ui_px(6),!b->checked,true,y_from,y_to);
            if(b->checked)vs_draw_str(e,"✓",2,y,n,epd_app_font_role(EPD_FONT_SMALL),true,128u,y_from,y_to);
        }
        if(b->kind==NOTE_QUOTE)vs_fill_rect(e,0,y,epd_ui_px(3),line->height+epd_ui_px(8),false,y_from,y_to);

        uint32_t a=e->caret.start,z=e->caret.end;if(a>z){uint32_t t=a;a=z;z=t;}
        bool active=e->editable&&b->id==e->caret.block;
        uint8_t base_thresh=(b->checked&&b->kind==NOTE_TASK)||b->kind==NOTE_QUOTE?168u:148u;
        unsigned cur_style=0u;
        const lv_font_t *cur_font=font_for_style(b,0u);
        for(size_t p=line->begin;p<line->end;){
            unsigned st=b->span_count?flags_at(b,p):0u;
            if(st!=cur_style){cur_style=st;cur_font=font_for_style(b,st);}
            size_t end=next_char(b->text,p);
            uint32_t cp=codepoint(b->text,p);
            bool selected=active&&p>=a&&p<z;
            if(selected){
                int32_t w=advance(cur_font,cp);
                vs_fill_rect(e,x,y,w,line->height,false,y_from,y_to);
            }
            if(active&&a!=z&&p==a){
                vs_fill_rect(e,x,y,2,line->height,false,y_from,y_to);
                vs_draw_box(e,x-4,y+line->height-1,10,10,5,false,false,y_from,y_to);
            }
            if(active&&a==z&&p==e->caret.cursor)vs_fill_rect(e,x,y,2,line->height,false,y_from,y_to);
            int32_t w=vs_draw_glyph(e,cur_font,cp,x,y,selected,selected?128u:base_thresh,y_from,y_to);
            x+=w;p=end;
            if(active&&a!=z&&p==z){
                vs_fill_rect(e,x,y,2,line->height,false,y_from,y_to);
                vs_draw_box(e,x-4,y+line->height-1,10,10,5,false,false,y_from,y_to);
            }
        }
        if(active&&a==z&&e->caret.cursor==line->end)vs_fill_rect(e,x,y,2,line->height,false,y_from,y_to);
        if(!*b->text){
            vs_draw_str(e,e->note->count==1?composer_tr("开始书写","Start writing"):composer_tr("添加文字","Add text"),
                        x+4,y,e->width,epd_app_font_role(EPD_FONT_BODY),false,168u,y_from,y_to);
        }
    }
}

static void vscroll_ensure_window(notes_composer_t *e,int32_t scroll_y)
{
    int32_t max_win=(int32_t)VSCROLL_RING_PX-128;
    int32_t pad=LV_MIN(VSCROLL_PAD_PX,LV_MAX(64,(max_win-e->vs_vh)/2));
    int32_t vis_top=scroll_y,vis_bot=scroll_y+e->vs_vh;
    if(e->vs_win_bot<=e->vs_win_top||vis_top<e->vs_win_top-256||vis_bot>e->vs_win_bot+256){
        /* Cold start: rasterize visible viewport + 96 px so Frame 0 hits glass fast
         * and Frames 1-3 never trigger an immediate second rasterize stall. */
        int32_t init_pad=(e->vs_win_bot<=e->vs_win_top)?LV_MIN(VSCROLL_INIT_PAD_PX,pad):pad;
        int32_t wt=LV_MAX(0,vis_top-init_pad);
        int32_t wb=vis_bot+init_pad;
        if(wb-wt>max_win)wb=wt+max_win;
        vscroll_rasterize_range(e,wt,wb);
        e->vs_win_top=wt;e->vs_win_bot=wb;
        return;
    }
    if(vis_bot>e->vs_win_bot-VSCROLL_MARGIN_PX){
        int32_t nb=vis_bot+pad;
        if(nb>e->vs_win_bot){
            if(nb-e->vs_win_top>max_win)e->vs_win_top=nb-max_win;
            vscroll_rasterize_range(e,e->vs_win_bot,nb);
            e->vs_win_bot=nb;
        }
    }
    if(vis_top<e->vs_win_top+VSCROLL_MARGIN_PX&&e->vs_win_top>0){
        int32_t nt=LV_MAX(0,vis_top-pad);
        if(nt<e->vs_win_top){
            if(e->vs_win_bot-nt>max_win)e->vs_win_bot=nt+max_win;
            vscroll_rasterize_range(e,nt,e->vs_win_top);
            e->vs_win_top=nt;
        }
    }
}

static void vscroll_present(notes_composer_t *e)
{
    if(!e->vs_active||!e->vs_bits)return;
    /* Timestamp BEFORE present so ~4-5 ms render time never phase-beats against
     * the 12 ms timer / 8 ms touch cadence and halves the effective frame rate. */
    uint32_t t0=lv_tick_get();
    vscroll_ensure_window(e,e->vs_scroll_y);
    (void)epd_app_direct_pipe_vscroll((uint16_t)e->vs_vx,(uint16_t)e->vs_vy,
                                      (uint16_t)e->vs_vw,(uint16_t)e->vs_vh,
                                      e->vs_bits,(uint16_t)e->vs_vw,
                                      VSCROLL_RING_WORDS,e->vs_scroll_y);
    epd_app_direct_pipe_commit();
    e->vs_commit_tick=t0;
    e->vs_retire_tick=t0;
    e->vs_dirty_scroll=false;
}

static void vscroll_sync_lvgl(notes_composer_t *e)
{
    lv_display_t *disp=lv_display_get_default();
    if(disp)lv_display_enable_invalidation(disp,false);
    lv_obj_scroll_to_y(e->viewport,e->vs_scroll_y,LV_ANIM_OFF);
    lv_obj_update_layout(e->viewport);
    if(disp)lv_display_enable_invalidation(disp,true);
}

static void vscroll_timer_cb(lv_timer_t *timer)
{
    notes_composer_t *e=lv_timer_get_user_data(timer);
    if(!e||!e->vs_active)return;
    if(!epd_app_direct_pipe_active()){
        vscroll_stop(e,true);
        return;
    }
    uint32_t now=lv_tick_get();
    if(e->vs_dragging){
        if(e->vs_dirty_scroll&&lv_tick_elaps(e->vs_commit_tick)>=VSCROLL_DRAG_TICK_MS){
            vscroll_present(e);
        }else if(lv_tick_elaps(e->vs_retire_tick)>=48u){
            epd_app_direct_pipe_commit();
            e->vs_retire_tick=now;
        }
        return;
    }
    if(e->vs_coasting){
        e->vs_scroll_fp+=e->vs_vel_fp;
        int32_t next_y=(e->vs_scroll_fp+128)>>8;
        bool hit_edge=false;
        if(next_y<=0){next_y=0;e->vs_scroll_fp=0;hit_edge=true;}
        else if(next_y>=e->vs_max_scroll){next_y=e->vs_max_scroll;e->vs_scroll_fp=next_y<<8;hit_edge=true;}
        e->vs_vel_fp=(e->vs_vel_fp*93)/100;
        if(hit_edge||LV_ABS(e->vs_vel_fp)<96){
            e->vs_coasting=false;
            e->vs_vel_fp=0;
            e->vs_idle_since=now;
        }
        if(next_y!=e->vs_scroll_y){
            e->vs_scroll_y=next_y;
            vscroll_present(e);
        }else if(lv_tick_elaps(e->vs_retire_tick)>=48u){
            epd_app_direct_pipe_commit();
            e->vs_retire_tick=now;
        }
        if(!e->vs_coasting)vscroll_sync_lvgl(e);
        return;
    }
    /* Warm idle window: keep pipe & bitplane hot for rapid consecutive flicks */
    if(lv_tick_elaps(e->vs_idle_since)>=VSCROLL_KEEPALIVE_MS){
        vscroll_stop(e,true);
        return;
    }
    if(lv_tick_elaps(e->vs_retire_tick)>=48u){
        epd_app_direct_pipe_commit();
        e->vs_retire_tick=now;
    }
}

static bool vscroll_begin(notes_composer_t *e)
{
    lv_area_t vp;
    lv_obj_get_coords(e->viewport,&vp);
    int32_t vx=vp.x1,vy=vp.y1,vw=vp.x2-vp.x1+1,vh=vp.y2-vp.y1+1;
    int32_t max_scroll=LV_MAX(0,(int32_t)lv_obj_get_height(e->canvas)-vh);
    if(max_scroll<=0||vx<0||vy<0||vw<=0||vh<=0||vx+vw>684||vy+vh>1216)return false;

    lv_obj_t *scr=lv_obj_get_screen(e->viewport);
    if(!scr)return false;

    if(e->vs_active){
        if(e->vs_vx==vx&&e->vs_vy==vy&&e->vs_vw==vw&&e->vs_vh==vh&&
           e->vs_screen==scr&&epd_app_direct_pipe_active()){
            e->vs_max_scroll=max_scroll;
            lv_obj_remove_flag(e->viewport,LV_OBJ_FLAG_SCROLLABLE);
            if(e->vs_timer)lv_timer_set_period(e->vs_timer,VSCROLL_DRAG_POLL_MS);
            return true;
        }
        vscroll_stop(e,true);
    }

    size_t bits_bytes=(size_t)vw*VSCROLL_RING_WORDS*sizeof(uint64_t);
    uint64_t *bits=note_alloc(bits_bytes);
    if(!bits)return false;
    uint8_t *gbuf=note_alloc(4096u);
    if(!gbuf){note_free(bits);return false;}

    /* 11B/26W/0pre shallow-well scroll pipe: 129 ms snappy onset, 117-222 ms clean erase */
    if(!epd_app_direct_pipe_begin(scr,EPD_PIPE_FLAG_TURBO|EPD_PIPE_FLAG_NO_SETTLE|EPD_PIPE_FLAG_NO_POLISH)){
        note_free(gbuf);note_free(bits);
        return false;
    }

    e->vs_bits=bits;
    e->vs_glyph_buf=gbuf;
    e->vs_screen=scr;
    e->vs_vx=vx;e->vs_vy=vy;e->vs_vw=vw;e->vs_vh=vh;
    e->vs_max_scroll=max_scroll;
    e->vs_scroll_y=LV_CLAMP(0,(int32_t)lv_obj_get_scroll_y(e->viewport),max_scroll);
    e->vs_scroll_fp=e->vs_scroll_y<<8;
    e->vs_win_top=0;e->vs_win_bot=0;
    e->vs_dirty_scroll=false;
    e->vs_active=true;
    e->vs_commit_tick=lv_tick_get()-VSCROLL_TICK_MS;
    e->vs_retire_tick=lv_tick_get();
    e->vs_idle_since=lv_tick_get();

    lv_obj_remove_flag(e->viewport,LV_OBJ_FLAG_SCROLLABLE);
    if(!e->vs_timer)e->vs_timer=lv_timer_create(vscroll_timer_cb,VSCROLL_DRAG_POLL_MS,e);
    else{lv_timer_set_period(e->vs_timer,VSCROLL_DRAG_POLL_MS);lv_timer_reset(e->vs_timer);lv_timer_resume(e->vs_timer);}
    return true;
}

static void vscroll_stop(notes_composer_t *e,bool sync_lvgl)
{
    if(!e)return;
    bool was_active=e->vs_active;
    e->vs_active=false;
    e->vs_dragging=false;
    e->vs_coasting=false;
    e->vs_dirty_scroll=false;
    e->vs_vel_fp=0;
    if(e->vs_timer)lv_timer_pause(e->vs_timer);
    if(was_active){
        if(e->vs_screen&&epd_app_direct_pipe_active())
            epd_app_direct_pipe_end(e->vs_screen,false);
        e->vs_screen=NULL;
        if(sync_lvgl&&e->viewport)vscroll_sync_lvgl(e);
        if(e->viewport&&!e->selecting)lv_obj_add_flag(e->viewport,LV_OBJ_FLAG_SCROLLABLE);
    }
    if(e->vs_bits){note_free(e->vs_bits);e->vs_bits=NULL;}
    if(e->vs_glyph_buf){note_free(e->vs_glyph_buf);e->vs_glyph_buf=NULL;}
    e->vs_win_top=e->vs_win_bot=0;
}
#endif

static void sync_input(notes_composer_t *e)
{
    note_block_t *b=note_find(e->note,e->caret.block);
    if(!b||attachment(b)||(e->hide_completed&&b->kind==NOTE_TASK&&b->checked)){
        b=NULL;
        for(size_t i=0;i<e->note->count;i++){note_block_t *candidate=e->note->blocks+i;
            if(attachment(candidate)||(e->hide_completed&&candidate->kind==NOTE_TASK&&candidate->checked))continue;
            if(!b||candidate->id<e->caret.block)b=candidate;
        }
        e->caret=(notes_caret_t){.block=b?b->id:0,.scroll=-1};
    }
    e->updating=true;
    if(!b){lv_textarea_set_text(e->input,"");lv_obj_add_state(e->input,LV_STATE_DISABLED);e->updating=false;return;}
    lv_obj_remove_state(e->input,LV_STATE_DISABLED);
    size_t length=strlen(b->text);e->caret.cursor=LV_MIN(e->caret.cursor,length);e->caret.start=LV_MIN(e->caret.start,length);e->caret.end=LV_MIN(e->caret.end,length);
    while(e->caret.cursor&&((unsigned char)b->text[e->caret.cursor]&0xc0)==0x80)--e->caret.cursor;
    while(e->caret.start&&((unsigned char)b->text[e->caret.start]&0xc0)==0x80)--e->caret.start;
    while(e->caret.end&&((unsigned char)b->text[e->caret.end]&0xc0)==0x80)--e->caret.end;
    lv_obj_t *l=lv_textarea_get_label(e->input);uint32_t a=e->caret.start,z=e->caret.end;if(a>z){uint32_t t=a;a=z;z=t;}
    lv_textarea_set_text(e->input,b->text);lv_textarea_set_cursor_pos(e->input,characters(b->text,a==z?e->caret.cursor:z));
    lv_label_set_text_selection_start(l,a==z?LV_LABEL_TEXT_SELECTION_OFF:characters(b->text,a));
    lv_label_set_text_selection_end(l,a==z?LV_LABEL_TEXT_SELECTION_OFF:characters(b->text,z));e->updating=false;
}
static void ensure_caret(notes_composer_t *e)
{
    for(size_t i=0;i<e->count;i++) {text_line_t *l=e->lines+i;if(l->insertion)continue;note_block_t *b=e->note->blocks+l->block;
        if(b->id!=e->caret.block||e->caret.cursor<l->begin||e->caret.cursor>l->end)continue;
        int top=lv_obj_get_scroll_y(e->viewport),height=lv_obj_get_height(e->viewport);
        if(l->y<top)lv_obj_scroll_to_y(e->viewport,l->y,LV_ANIM_OFF);
        else if(l->y+l->height>top+height)lv_obj_scroll_to_y(e->viewport,l->y+l->height-height+epd_ui_px(16),LV_ANIM_OFF);break;}
}
static void input_changed(lv_event_t *event)
{
    notes_composer_t *e=lv_event_get_user_data(event);if(e->updating)return;
    const char *s=lv_textarea_get_text(e->input);size_t cursor=note_byte_offset(s,lv_textarea_get_cursor_pos(e->input));
    size_t prefix=LV_MIN(edit_prefix(e,s),LV_MIN(e->caret.start,e->caret.end));
    if(e->callback(COMPOSE_EDIT,e->caret.block,s,e->user)){
        e->caret.cursor=e->caret.start=e->caret.end=(uint32_t)cursor;layout_edit(e,prefix);ensure_caret(e);
    }else sync_input(e);
}
static void input_insert(lv_event_t *event)
{
    notes_composer_t *e=lv_event_get_user_data(event);if(e->updating||e->caret.start==e->caret.end)return;
    const char *old=lv_textarea_get_text(e->input),*insert=lv_event_get_param(event);
    size_t a=LV_MIN(e->caret.start,e->caret.end),z=LV_MAX(e->caret.start,e->caret.end),length=strlen(old);
    size_t bytes=insert[0]==LV_KEY_DEL&&!insert[1]?0:strlen(insert);
    lv_textarea_set_insert_replace(e->input,"");
    if(z>length||length-(z-a)+bytes>NOTE_TEXT_LIMIT)return;
    char *replacement=note_alloc(length-(z-a)+bytes+1);if(!replacement)return;
    memcpy(replacement,old,a);memcpy(replacement+a,insert,bytes);memcpy(replacement+a+bytes,old+z,length-z+1);
    if(e->callback(COMPOSE_EDIT,e->caret.block,replacement,e->user)){
        e->caret.cursor=e->caret.start=e->caret.end=(uint32_t)(a+bytes);layout_edit(e,a);sync_input(e);ensure_caret(e);
    }
    note_free(replacement);
    lv_textarea_set_insert_replace(e->input,"");
}
static text_line_t *hit(notes_composer_t *e,lv_point_t *p,uint32_t *offset)
{
    lv_area_t a,visible;lv_obj_get_coords(e->canvas,&a);lv_obj_get_coords(e->viewport,&visible);int y=p->y-a.y1,x=p->x-a.x1;
    if(x<0||x>=e->width||p->y<visible.y1||p->y>visible.y2)return NULL;
    for(size_t i=0;i<e->count;i++){text_line_t *l=e->lines+i;
        if(l->insertion){if(y>=l->y&&(y<l->y+l->height||i+1==e->count)){*offset=0;return l;}continue;}
        if(attachment(e->note->blocks+l->block)){
            if(y>=l->y&&y<l->y+l->height){*offset=0;return l;}continue;
        }
        if(y<l->y-epd_ui_px(12))continue;
        if(y>l->y+l->height+epd_ui_px(12)&&i+1<e->count)continue;
        note_block_t *b=e->note->blocks+l->block;int at=l->x;size_t q=l->begin;
        for(;q<l->end;q=next_char(b->text,q)){int w=advance(font_at(b,q),codepoint(b->text,q));if(x<at+w/2)break;at+=w;}
        *offset=(uint32_t)q;return l;}
    return NULL;
}
static void pointer(lv_event_t *event)
{
    notes_composer_t *e=lv_event_get_user_data(event);lv_indev_t *indev=lv_event_get_indev(event);if(!indev)return;
    lv_point_t p;lv_indev_get_point(indev,&p);lv_event_code_t code=lv_event_get_code(event);
#ifndef NOTES_HOST
    if(code==LV_EVENT_PRESSED){
        e->pressed=p;e->moved=false;e->selecting=false;
        e->vs_dragging=false;
        e->vs_suppress_click=e->vs_coasting;
        if(e->vs_coasting){
            e->vs_coasting=false;
            e->vs_vel_fp=0;
            e->vs_idle_since=lv_tick_get();
            vscroll_sync_lvgl(e);
        }
        e->vs_start_scroll=e->vs_active?e->vs_scroll_y:(int32_t)lv_obj_get_scroll_y(e->viewport);
        e->vs_last_py=p.y;
        e->vs_last_tick=lv_tick_get();
        e->vs_vel_fp=0;
    }else if(code==LV_EVENT_PRESSING){
        int32_t dx=p.x-e->pressed.x,dy=p.y-e->pressed.y;
        if(LV_ABS(dx)>epd_ui_px(12)||LV_ABS(dy)>epd_ui_px(12))e->moved=true;
        if(!e->selecting&&!e->vs_dragging&&LV_ABS(dy)>=VSCROLL_DRAG_THRESH&&LV_ABS(dy)>=LV_ABS(dx)&&
           e->pressed.y>=48&&e->pressed.y<1216-48){
            int32_t cur_y=e->vs_active?e->vs_scroll_y:(int32_t)lv_obj_get_scroll_y(e->viewport);
            int32_t max_y=LV_MAX(0,(int32_t)lv_obj_get_height(e->canvas)-(int32_t)lv_obj_get_height(e->viewport));
            bool can_move=e->vs_active||(dy<0&&cur_y<max_y)||(dy>0&&cur_y>0);
            if(can_move&&vscroll_begin(e)){
                e->vs_dragging=true;
                e->moved=true;
                e->vs_start_scroll=e->vs_scroll_y;
            }
        }
        if(e->vs_dragging){
            if(!epd_app_direct_pipe_active()){
                vscroll_stop(e,true);
            }else{
                uint32_t now=lv_tick_get();
                uint32_t dt=lv_tick_elaps(e->vs_last_tick);
                if(p.y!=e->vs_last_py&&dt>=4u){
                    int32_t inst_v=((e->vs_last_py-p.y)*256*(int32_t)VSCROLL_TICK_MS)/(int32_t)dt;
                    inst_v=LV_CLAMP(-96*256,inst_v,96*256);
                    e->vs_vel_fp=(e->vs_vel_fp*5+inst_v*3)/8;
                    e->vs_last_py=p.y;
                    e->vs_last_tick=now;
                }else if(dt>45u){
                    e->vs_vel_fp=e->vs_vel_fp/2;
                    e->vs_last_tick=now;
                }
                int32_t next_y=LV_CLAMP(0,e->vs_start_scroll-dy,e->vs_max_scroll);
                if(next_y!=e->vs_scroll_y){
                    e->vs_scroll_y=next_y;
                    e->vs_scroll_fp=next_y<<8;
                    e->vs_dirty_scroll=true;
                    /* Let epd_input_read() drain the full touch FIFO to the live finger Y
                     * before presenting in lv_timer_handler() in the same main-loop turn. */
                    if(e->vs_timer&&lv_tick_elaps(e->vs_commit_tick)>=VSCROLL_DRAG_TICK_MS)
                        lv_timer_ready(e->vs_timer);
                }
            }
            return;
        }
    }else if(code==LV_EVENT_RELEASED||code==LV_EVENT_PRESS_LOST){
        if(e->vs_dragging){
            e->vs_dragging=false;
            if(e->vs_dirty_scroll&&e->vs_active)vscroll_present(e);
            if(e->vs_timer)lv_timer_set_period(e->vs_timer,VSCROLL_TICK_MS);
            uint32_t now=lv_tick_get();
            if(code==LV_EVENT_RELEASED&&e->vs_active&&
               lv_tick_elaps(e->vs_last_tick)<=70u&&LV_ABS(e->vs_vel_fp)>=(3<<8)){
                e->vs_coasting=true;
            }else{
                e->vs_coasting=false;
                e->vs_vel_fp=0;
                e->vs_idle_since=now;
                if(e->vs_active)vscroll_sync_lvgl(e);
            }
            return;
        }
        if(!e->vs_active)lv_obj_add_flag(e->viewport,LV_OBJ_FLAG_SCROLLABLE);
        return;
    }else if(code==LV_EVENT_CLICKED){
        if(e->vs_suppress_click){e->vs_suppress_click=false;return;}
        if(!e->moved&&!e->selecting&&e->vs_active)vscroll_stop(e,true);
    }else if(code==LV_EVENT_LONG_PRESSED){
        if(e->vs_dragging)return;
        if(e->vs_active)vscroll_stop(e,true);
    }
#else
    if(code==LV_EVENT_RELEASED||code==LV_EVENT_PRESS_LOST){lv_obj_add_flag(e->viewport,LV_OBJ_FLAG_SCROLLABLE);return;}
    if(code==LV_EVENT_PRESSING&&(LV_ABS(p.x-e->pressed.x)>epd_ui_px(12)||LV_ABS(p.y-e->pressed.y)>epd_ui_px(12)))e->moved=true;
#endif
    uint32_t offset; text_line_t *line=hit(e,&p,&offset);if(!line)return;
    if(line->insertion){
        if(code==LV_EVENT_PRESSED){e->pressed=p;e->moved=e->selecting=false;}
        else if(code==LV_EVENT_CLICKED&&!e->moved&&!e->selecting)e->callback(COMPOSE_INSERT,line->block,NULL,e->user);
        return;
    }
    note_block_t *b=e->note->blocks+line->block;
    if(code==LV_EVENT_PRESSED){e->pressed=p;e->moved=false;e->selecting=false;e->pressed_block=b->id;e->anchor=offset;}
    else if(code==LV_EVENT_LONG_PRESSED&&e->editable&&!attachment(b)){
        e->selecting=true;e->caret.block=b->id;e->caret.start=offset;e->caret.end=(uint32_t)next_char(b->text,offset);e->caret.cursor=e->caret.end;
        lv_obj_remove_flag(e->viewport,LV_OBJ_FLAG_SCROLLABLE);sync_input(e);lv_obj_invalidate(e->canvas);
    }else if(code==LV_EVENT_PRESSING){
        if(LV_ABS(p.x-e->pressed.x)>epd_ui_px(12)||LV_ABS(p.y-e->pressed.y)>epd_ui_px(12))e->moved=true;
        if(e->selecting&&b->id==e->caret.block){e->caret.end=offset;e->caret.cursor=offset;sync_input(e);lv_obj_invalidate(e->canvas);}
    }else if(code==LV_EVENT_CLICKED&&!e->moved&&!e->selecting){
        lv_area_t a;lv_obj_get_coords(e->canvas,&a);
        if(b->kind==NOTE_TASK&&p.x<a.x1+epd_ui_px(42)){e->callback(COMPOSE_CHECK,b->id,NULL,e->user);layout(e);return;}
        if(attachment(b)){e->callback(COMPOSE_ATTACHMENT,b->id,NULL,e->user);return;}
        e->caret.block=b->id;e->caret.cursor=e->caret.start=e->caret.end=offset;sync_input(e);lv_obj_invalidate(e->canvas);
        e->callback(COMPOSE_FOCUS,b->id,NULL,e->user);
    }
}
static void deleted(lv_event_t *event)
{
    notes_composer_t *e=lv_event_get_user_data(event);
#ifndef NOTES_HOST
    vscroll_stop(e,false);
    if(e->vs_timer){lv_timer_delete(e->vs_timer);e->vs_timer=NULL;}
#endif
    note_free(e->lines);note_free(e);
}
notes_composer_t *notes_composer_create(lv_obj_t *parent,note_t *note,bool editable,int width,int height,notes_compose_cb cb,void *user)
{
    notes_composer_t *e=note_alloc(sizeof(*e));if(!e)return NULL;e->note=note;e->editable=editable;e->width=width;e->callback=cb;e->user=user;
    e->viewport=lv_obj_create(parent);epd_app_object_init(e->viewport);lv_obj_set_size(e->viewport,width,height);lv_obj_add_flag(e->viewport,LV_OBJ_FLAG_SCROLLABLE);lv_obj_set_scroll_dir(e->viewport,LV_DIR_VER);lv_obj_set_scrollbar_mode(e->viewport,LV_SCROLLBAR_MODE_OFF);
    e->canvas=lv_obj_create(e->viewport);epd_app_object_init(e->canvas);lv_obj_set_width(e->canvas,width);lv_obj_add_flag(e->canvas,LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(e->canvas,draw,LV_EVENT_DRAW_MAIN,e);lv_obj_add_event_cb(e->canvas,pointer,LV_EVENT_PRESSED,e);lv_obj_add_event_cb(e->canvas,pointer,LV_EVENT_PRESSING,e);lv_obj_add_event_cb(e->canvas,pointer,LV_EVENT_LONG_PRESSED,e);lv_obj_add_event_cb(e->canvas,pointer,LV_EVENT_RELEASED,e);lv_obj_add_event_cb(e->canvas,pointer,LV_EVENT_PRESS_LOST,e);lv_obj_add_event_cb(e->canvas,pointer,LV_EVENT_CLICKED,e);
    e->input=lv_textarea_create(parent);epd_app_object_init(e->input);lv_obj_set_size(e->input,width,1);lv_obj_set_style_opa(e->input,LV_OPA_TRANSP,0);lv_obj_set_style_text_font(e->input,&input_font,0);
    lv_textarea_set_text(e->input,"");lv_textarea_set_text_selection(e->input,true);lv_obj_add_event_cb(e->input,input_changed,LV_EVENT_VALUE_CHANGED,e);lv_obj_add_event_cb(e->input,input_insert,LV_EVENT_INSERT,e);
    lv_obj_add_event_cb(e->viewport,deleted,LV_EVENT_DELETE,e);layout(e);return e;
}
lv_obj_t *notes_composer_input(notes_composer_t *e){return e?e->input:NULL;}
lv_obj_t *notes_composer_viewport(notes_composer_t *e){return e?e->viewport:NULL;}
void notes_composer_resize(notes_composer_t *e,int height)
{
    if(!e)return;
#ifndef NOTES_HOST
    vscroll_stop(e,true);
#endif
    lv_obj_set_height(e->viewport,LV_MAX(epd_ui_px(100),height));ensure_caret(e);
}
void notes_composer_refresh(notes_composer_t *e){if(e){layout(e);sync_input(e);}}
void notes_composer_poll(notes_composer_t *e)
{
    if(!e||!e->editable||e->updating||e->caret.start!=e->caret.end)return;
    uint32_t cursor=(uint32_t)note_byte_offset(lv_textarea_get_text(e->input),lv_textarea_get_cursor_pos(e->input));
    if(cursor!=e->caret.cursor){e->caret.cursor=e->caret.start=e->caret.end=cursor;ensure_caret(e);lv_obj_invalidate(e->canvas);}
}
void notes_composer_caret(notes_composer_t *e,notes_caret_t *s,bool restore)
{
    if(!e)return;
    if(restore){
#ifndef NOTES_HOST
        vscroll_stop(e,false);
#endif
        e->caret=*s;sync_input(e);
        if(e->caret.scroll<0){lv_obj_update_layout(e->viewport);ensure_caret(e);}
        else lv_obj_scroll_to_y(e->viewport,e->caret.scroll,LV_ANIM_OFF);
    }else{
        *s=e->caret;
#ifndef NOTES_HOST
        s->scroll=e->vs_active?e->vs_scroll_y:lv_obj_get_scroll_y(e->viewport);
#else
        s->scroll=lv_obj_get_scroll_y(e->viewport);
#endif
    }
}
bool notes_composer_selection(notes_composer_t *e,uint32_t *id,uint32_t *a,uint32_t *z)
{if(!e||e->caret.start==e->caret.end)return false;*id=e->caret.block;*a=LV_MIN(e->caret.start,e->caret.end);*z=LV_MAX(e->caret.start,e->caret.end);return true;}
void notes_composer_scroll(notes_composer_t *e,int dir)
{
    if(!e)return;
#ifndef NOTES_HOST
    vscroll_stop(e,true);
#endif
    lv_obj_scroll_to_y(e->viewport,LV_MAX(0,lv_obj_get_scroll_y(e->viewport)+dir*(lv_obj_get_height(e->viewport)-epd_ui_px(40))),LV_ANIM_OFF);
}
void notes_composer_stop_scroll(notes_composer_t *e)
{
#ifndef NOTES_HOST
    vscroll_stop(e,true);
#else
    (void)e;
#endif
}
void notes_composer_hide_completed(notes_composer_t *e,bool hide){if(e){e->hide_completed=hide;layout(e);}}
