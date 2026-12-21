#include "app_service_internal.h"
#include "storage_internal.h"
#include "ui_internal.h"
#include "platform/epd_app.h"
#include "ui_ai_settings.h"
#include "ui_settings_list.h"
#include "ui_shell.h"
#include "app_files.h"
#include "ai/ai_settings.h"
#include "app_service.h"
#include "epd_memory.h"
#include "storage.h"
#include "system_reset_guard.h"
#include "oobe_store.h"
#include "boards/board_service.h"
#include "services/cloud/epd_eval.h"
#include <rtm.h>

#define AI_EXPORT_FILE STORAGE_SD_ROOT "/ai-services.json"

enum {
    A_ENABLED = -16000, A_DEFAULT, A_MODELS, A_PORTAL, A_DELETE,
    A_IMPORT, A_EXPORT, A_TEST, A_CANCEL_TEST, A_GRANTS, A_RELOAD,
    A_CONFIRM, A_STATUS, A_STATUS_SVC, A_STATUS_JOB, A_APP,
    A_INFO_NAME, A_INFO_HOST, A_INFO_KEY,
    A_PROFILE = -17000, A_MODEL = -17100, A_GRANT = -17600
};
typedef enum { V_LIST, V_EDIT, V_MODELS, V_GRANTS } ai_view_mode_t;
typedef struct {
    lv_obj_t *title, *body;
    ui_settings_list_t *list;
    ai_settings_snapshot_t snapshot, incoming;
    ai_settings_job_t job;
    ai_profile_t draft;
    ai_settings_result_t result;
    ui_settings_list_row_t rows[AI_MAX_GRANTS + 16];
    char values[EPD_AI_MAX_PROFILES][EPD_AI_MODEL_SIZE + 80];
    char http_detail[24], import_path[AI_SETTINGS_PATH_SIZE], app[32];
    char selected_id[EPD_AI_ID_SIZE];
    uint32_t ticket, confirmation_serial, locale, scale;
    uint32_t candidate_id, card_session;
    int32_t bottom, width;
    int confirmation;
    ai_view_mode_t mode;
    bool redraw, has_secret, selector, import_pending, cancelling;
    epd_ai_error_t error, service_error;
} ai_view_t;

static rt_thread_t ui_owner;
static char selecting_app[32];
static bool selecting;
static void render(ai_view_t *view);
static bool submit(ai_view_t *view, ai_settings_operation_t operation);

static ai_view_t *page(void)
{
    return current && (current->id == UI_PAGE_AI_SETTINGS || current->id == UI_PAGE_AI_SELECT) ? current->feature : NULL;
}

static void wipe(void *memory, size_t size)
{
    volatile unsigned char *bytes = memory;
    while (size--) *bytes++ = 0;
}

static const char *error_text(epd_ai_error_t error)
{
    switch (error) {
    case EPD_AI_OK: return epd_get_str(ai_saved);
    case EPD_AI_INVALID: return epd_get_str(ai_error_invalid);
    case EPD_AI_UNSUPPORTED: return epd_get_str(ai_error_unsupported);
    case EPD_AI_UNAUTHORIZED: return epd_get_str(ai_error_unauthorized);
    case EPD_AI_BUSY: return epd_get_str(ai_error_busy);
    case EPD_AI_NO_MEMORY: return epd_get_str(ai_error_memory);
    case EPD_AI_NO_NETWORK: return epd_get_str(ai_error_network);
    case EPD_AI_DNS: return epd_get_str(ai_error_dns);
    case EPD_AI_CONNECT: return epd_get_str(ai_error_connect);
    case EPD_AI_TLS: return epd_get_str(ai_error_tls);
    case EPD_AI_AUTH: return epd_get_str(ai_error_auth);
    case EPD_AI_RATE_LIMIT: return epd_get_str(ai_error_rate);
    case EPD_AI_SERVER: return epd_get_str(ai_error_server);
    case EPD_AI_PROTOCOL: return epd_get_str(ai_error_protocol);
    case EPD_AI_LIMIT: return epd_get_str(ai_error_limit);
    case EPD_AI_TIMEOUT: return epd_get_str(ai_error_timeout);
    case EPD_AI_CANCELLED: return epd_get_str(ai_error_cancelled);
    case EPD_AI_INCOMPLETE: return epd_get_str(ai_error_incomplete);
    case EPD_AI_STORAGE: return epd_get_str(ai_error_storage);
    case EPD_AI_NOT_FOUND: return epd_get_str(ai_error_not_found);
    default: return epd_get_str(ai_error_protocol);
    }
}

static void show_error(ai_view_t *view, epd_ai_error_t error)
{
    view->error = error;
    view->redraw = true;
    popup_open(error_text(error), NULL);
}

static bool locked(const ai_view_t *view)
{
    return view->ticket && view->job.operation != AI_SETTINGS_TEST;
}

static bool service_allowed(void)
{
    return current && current->foreground && !storage_changing() && !storage_release_requested() &&
        !board_power_pending() && !system_reset_blocks_apps() && !app_service_stopping();
}

static void reload_edit(ai_view_t *view)
{
    if (!view->selected_id[0]) return;
    if (ai_settings_profile_get(view->selected_id, &view->draft, &view->has_secret) != EPD_AI_OK) {
        view->mode = V_LIST;
        view->selected_id[0] = 0;
        wipe(&view->draft, sizeof(view->draft));
    }
}

static bool refresh_service(ai_view_t *view)
{
    epd_ai_error_t error = service_allowed() ? ai_settings_start() : EPD_AI_BUSY;
    if (error == EPD_AI_OK) error = ai_settings_snapshot(&view->incoming);
    if (error == EPD_AI_OK) {
        bool gen_changed = view->snapshot.generation != view->incoming.generation;
        if (gen_changed ||
            view->snapshot.initialized != view->incoming.initialized ||
            view->snapshot.stopping != view->incoming.stopping ||
            view->snapshot.initialization_error != view->incoming.initialization_error) view->redraw = true;
        view->snapshot = view->incoming;
        if (gen_changed && !view->ticket && (view->mode == V_EDIT || view->mode == V_MODELS))
            reload_edit(view);
    }
    if (view->service_error != error) view->redraw = true;
    view->service_error = error;
    return error == EPD_AI_OK && view->snapshot.initialized && !view->snapshot.stopping;
}

static void format_host(const char *endpoint, char *out, size_t cap)
{
    const char *p = strstr(endpoint, "://");
    p = p ? p + 3 : endpoint;
    size_t len = strcspn(p, "/?#");
    if (!len) len = strlen(p);
    if (len >= cap) {
        if (cap > 4) { memcpy(out, p, cap - 4); memcpy(out + cap - 4, "...", 4); }
        else if (cap) out[0] = 0;
    } else {
        memcpy(out, p, len);
        out[len] = 0;
    }
}

static void row(ai_view_t *view, size_t *count, int key, ui_settings_row_kind_t kind,
                const char *title, const char *value, bool enabled, bool checked)
{
    if (*count >= sizeof(view->rows) / sizeof(view->rows[0])) return;
    view->rows[(*count)++] = (ui_settings_list_row_t){.key = key, .kind = kind,
        .title = title, .value = value, .enabled = enabled && !locked(view), .checked = checked};
}
#define LINK(k,t,v) row(view,&n,k,UI_SETTINGS_ROW_LINK,epd_get_str(t),v,true,false)
#define AI_UI_SWITCH(k,t,b) row(view,&n,k,UI_SETTINGS_ROW_SWITCH,epd_get_str(t),NULL,true,b)
#define INFO(k,t,v) row(view,&n,k,UI_SETTINGS_ROW_INFO,epd_get_str(t),v,false,false)

static const char *service_name(ai_view_t *view, const char *id)
{
    for (size_t i = 0; i < view->snapshot.profile_count; ++i)
        if (!strcmp(id, view->snapshot.profiles[i].id)) return view->snapshot.profiles[i].name;
    return id;
}

static lv_ext_str_id_t title_id(const ai_view_t *view)
{
    if (view->selector) return LV_EXT_STR_ID(ai_select);
    switch (view->mode) {
    case V_MODELS: return LV_EXT_STR_ID(ai_models);
    case V_GRANTS: return LV_EXT_STR_ID(ai_grant);
    default: return LV_EXT_STR_ID(ai_title);
    }
}

static void render(ai_view_t *view)
{
    if (!view || !view->list || current->popup || !lv_refreshing_done()) return;
    uint32_t locale = epd_locale_revision(), scale = epd_ui_scale_revision();
    int32_t bottom = LV_MIN(ui_shell_content_bottom(), lv_obj_get_height(current->screen));
    int32_t width = lv_obj_get_width(current->screen);
    if (!view->redraw && view->locale == locale && view->scale == scale && view->bottom == bottom && view->width == width) return;
    int32_t top = LV_MAX(SETTINGS_CONTENT_Y, SETTINGS_TITLE_Y + ui_font_settings_title()->line_height + epd_ui_px(32));
    lv_obj_set_pos(view->title, SETTINGS_TITLE_X, SETTINGS_TITLE_Y);
    lv_obj_set_size(view->title, LV_MAX(1, width - SETTINGS_TITLE_X - MARGIN), ui_font_settings_title()->line_height);
    lv_obj_set_style_text_font(view->title, ui_font_settings_title(), 0);
    text_update(view->title, LV_EXT_STR_GET(title_id(view)));
    lv_obj_set_pos(view->body, 0, top);
    lv_obj_set_size(view->body, width, LV_MAX(1, bottom - top));
    if (!ui_settings_list_refresh_fonts(view->list, ui_font_settings_body(), ui_font_settings_value())) return;
    size_t n = 0;
    bool eval = epd_eval_is_active();
    epd_ai_profile_t *profile = &view->draft.public;
    switch (view->mode) {
    case V_LIST:
        if (view->selector) INFO(A_APP, ai_app, view->app);
        for (size_t i = 0; i < view->snapshot.profile_count; ++i) {
            epd_ai_profile_t *p = &view->snapshot.profiles[i];
            snprintf(view->values[i], sizeof(view->values[i]), "%s%s%s",
                p->model_count ? p->models[0].id : epd_get_str(ai_none),
                (!p->enabled || p->is_default) ? " · " : "",
                !p->enabled ? epd_get_str(ai_disabled) : p->is_default ? epd_get_str(ai_default) : "");
            row(view, &n, A_PROFILE + (int)i, UI_SETTINGS_ROW_LINK, p->name, view->values[i],
                view->selector ? (p->enabled && p->model_count) : true, false);
        }
        if (view->snapshot.initialized && !view->snapshot.profile_count) INFO(A_STATUS, ai_empty, NULL);
        if (!view->selector && !eval) {
            LINK(A_PORTAL, ai_web_config, NULL);
            if (!oobe_blocks_apps()) {
                LINK(A_IMPORT, ai_import, NULL);
                LINK(A_EXPORT, ai_export, NULL);
            }
            LINK(A_GRANTS, ai_grant, NULL);
        }
        break;
    case V_EDIT:
        format_host(view->draft.endpoint, view->values[0], 40);
        INFO(A_INFO_NAME, ai_name, profile->name);
        INFO(A_INFO_HOST, ai_endpoint, view->values[0][0] ? view->values[0] : epd_get_str(ai_none));
        INFO(A_INFO_KEY, ai_key, view->has_secret ? epd_get_str(ai_key_set) : epd_get_str(ai_key_empty));
        if (!eval) AI_UI_SWITCH(A_ENABLED, ai_enabled, profile->enabled);
        AI_UI_SWITCH(A_DEFAULT, ai_default, profile->is_default);
        LINK(A_MODELS, ai_models, profile->model_count ? profile->models[0].id : epd_get_str(ai_none));
        LINK(A_TEST, ai_test, NULL);
        if (!eval) {
            LINK(A_PORTAL, ai_web_manage, NULL);
            LINK(A_DELETE, ai_delete, NULL);
        }
        break;
    case V_MODELS:
        for (unsigned i = 0; i < profile->model_count; ++i)
            row(view, &n, A_MODEL + (int)i, UI_SETTINGS_ROW_CHOICE, profile->models[i].id, NULL, true, i == 0);
        break;
    case V_GRANTS:
        for (size_t i = 0; i < view->snapshot.grant_count; ++i)
            row(view, &n, A_GRANT + (int)i, UI_SETTINGS_ROW_LINK, view->snapshot.grants[i].app,
                service_name(view, view->snapshot.grants[i].profile), true, false);
        if (!view->snapshot.grant_count) INFO(A_STATUS, ai_no_grants, NULL);
        break;
    }
    if (view->service_error || !view->snapshot.initialized || view->snapshot.stopping) {
        epd_ai_error_t error = view->service_error ? view->service_error : view->snapshot.initialization_error;
        INFO(A_STATUS_SVC, ai_status, error && error != EPD_AI_BUSY ? error_text(error) : epd_get_str(ai_loading));
        LINK(A_RELOAD, ai_retry, NULL);
    }
    if (view->ticket) {
        INFO(A_STATUS_JOB, ai_status, view->job.operation == AI_SETTINGS_TEST ?
            (view->cancelling ? epd_get_str(ai_cancelling) : epd_get_str(ai_test_pending)) : epd_get_str(ai_processing));
        if (view->job.operation == AI_SETTINGS_TEST) LINK(A_CANCEL_TEST, ai_cancel, NULL);
    }
    if (!ui_settings_list_set_rows(view->list, view->rows, n)) return;
    ui_settings_list_set_group(view->list, current->group);
    view->locale = locale; view->scale = scale; view->bottom = bottom; view->width = width; view->redraw = false;
}
#undef LINK
#undef AI_UI_SWITCH
#undef INFO

static void selected(int key, void *context)
{
    if (current == context && current->foreground && !current->popup && !ui_shell_modal_visible() &&
        !storage_changing() && pending_page == NAV_IDLE) pending_page = key;
}

static bool copy_input(char *out, size_t capacity, const char *text)
{
    size_t n = strlen(text);
    if (!n || n >= capacity) return false;
    for (size_t i = 0; i < n; ++i) if ((unsigned char)text[i] < 32 || text[i] == 127) return false;
    memcpy(out, text, n + 1);
    return true;
}

static bool tf_path(const char *path)
{
    size_t root = strlen(STORAGE_SD_ROOT), n = strlen(path);
    return n > root + 6 && !strncmp(path, STORAGE_SD_ROOT, root) && path[root] == '/' &&
        !strstr(path, "/../") && !strstr(path, "/./") && !strchr(path, '\\') &&
        !strcmp(path + n - 5, ".json");
}

static void confirm(ai_view_t *view, int action, lv_ext_str_id_t text, const char *detail)
{
    view->confirmation = action;
    popup_confirm_i18n(text, detail, A_CONFIRM);
    view->confirmation_serial = current->popup_serial;
}

static void discard_import(ai_view_t *view)
{
    if (view->candidate_id) ai_settings_import_discard(view->candidate_id);
    if (view->ticket && view->job.operation == AI_SETTINGS_IMPORT_PREPARE) {
        ai_settings_import_discard(view->ticket); view->ticket = 0;
    }
    view->candidate_id = 0;
}

static bool submit(ai_view_t *view, ai_settings_operation_t operation)
{
    if (locked(view)) return false;
    if (!refresh_service(view) && !((operation == AI_SETTINGS_RELOAD || operation == AI_SETTINGS_IMPORT_PREPARE ||
        operation == AI_SETTINGS_IMPORT) &&
        view->service_error == EPD_AI_OK && !view->snapshot.stopping)) {
        if (view->service_error && view->service_error != EPD_AI_BUSY) show_error(view, view->service_error);
        return false;
    }
    if (view->ticket) ai_settings_cancel(view->ticket);
    memset(&view->job, 0, sizeof(view->job));
    view->job.operation = operation;
    view->job.card_session = view->card_session; view->job.candidate_id = view->candidate_id;
    snprintf(view->job.profile_id, sizeof(view->job.profile_id), "%s",
             operation == AI_SETTINGS_DEFAULT && view->draft.public.is_default ? "" : view->selected_id);
    if (operation == AI_SETTINGS_SAVE_PROFILE) {
        view->job.profile = view->draft; view->job.keep_secret = true;
    }
    if (operation == AI_SETTINGS_TEST) {
        snprintf(view->job.profile_id, sizeof(view->job.profile_id), "%s", view->draft.public.id);
        snprintf(view->job.model_id, sizeof(view->job.model_id), "%s", view->draft.public.models[0].id);
    }
    snprintf(view->job.app_id, sizeof(view->job.app_id), "%s", view->app);
    snprintf(view->job.path, sizeof(view->job.path), "%s",
             operation == AI_SETTINGS_IMPORT_PREPARE ? view->import_path : AI_EXPORT_FILE);
    epd_ai_error_t error = ai_settings_submit(&view->job, &view->ticket);
    wipe(view->job.profile.secret, sizeof(view->job.profile.secret));
    view->cancelling = false; view->redraw = true;
    if (error != EPD_AI_OK) { view->ticket = 0; show_error(view, error); return false; }
    if (operation == AI_SETTINGS_IMPORT) view->candidate_id = 0;
    return true;
}

static bool imported(const char *path, void *context)
{
    ai_view_t *view = context;
    if (!tf_path(path) || !copy_input(view->import_path, sizeof(view->import_path), path)) {
        popup_open_i18n(LV_EXT_STR_ID(ai_error_tf), NULL); return false;
    }
    view->card_session = storage_card_session();
    view->import_pending = true; return true;
}

static void process(ai_view_t *view)
{
    if (!view || !current->foreground) return;
    refresh_service(view);
    if (current->popup || !service_allowed()) return;
    if (view->candidate_id) {
        discard_import(view);
        if (view->confirmation == A_IMPORT) view->confirmation = 0;
    }
    epd_ai_error_t error;
    if (view->import_pending) {
        view->import_pending = false;
        submit(view, AI_SETTINGS_IMPORT_PREPARE); return;
    }
    if (view->ticket) {
        error = ai_settings_poll(view->ticket, &view->result);
        if (error != EPD_AI_BUSY) {
            ai_settings_operation_t operation = view->job.operation;
            view->ticket = 0; view->redraw = true;
            if (error == EPD_AI_OK) error = view->result.error;
            if (operation == AI_SETTINGS_TEST && error == EPD_AI_OK && !view->result.complete &&
                view->result.finish != EPD_AI_FINISH_LENGTH)
                error = EPD_AI_INCOMPLETE;
            refresh_service(view);
            if (error != EPD_AI_OK) {
                if (operation == AI_SETTINGS_IMPORT_PREPARE || operation == AI_SETTINGS_IMPORT) discard_import(view);
                if (operation == AI_SETTINGS_SAVE_PROFILE || operation == AI_SETTINGS_DEFAULT) reload_edit(view);
                view->error = error;
                const char *detail = NULL;
                if (view->result.http_status &&
                    (view->result.http_status < 200 || view->result.http_status >= 300)) {
                    snprintf(view->http_detail, sizeof(view->http_detail), "HTTP %d", view->result.http_status);
                    detail = view->http_detail;
                }
                popup_open(error_text(error), detail); return;
            }
            if (operation == AI_SETTINGS_IMPORT_PREPARE) {
                view->candidate_id = view->result.candidate_id;
                confirm(view, A_IMPORT, LV_EXT_STR_ID(ai_import_confirm), view->import_path); return;
            } else if (operation == AI_SETTINGS_SAVE_PROFILE || operation == AI_SETTINGS_DEFAULT) {
                reload_edit(view);
            } else if (operation == AI_SETTINGS_TEST) {
                popup_open_i18n(LV_EXT_STR_ID(ai_test_success), NULL);
            } else if (operation == AI_SETTINGS_GRANT && view->selector) {
                if (!ui_navigation_back()) popup_open_i18n(LV_EXT_STR_ID(platform_back_failed), NULL);
                return;
            } else if (operation == AI_SETTINGS_REMOVE || operation == AI_SETTINGS_IMPORT) {
                view->mode = V_LIST; view->selected_id[0] = 0; wipe(&view->draft, sizeof(view->draft));
            } else if (operation == AI_SETTINGS_EXPORT) {
                popup_open_i18n(LV_EXT_STR_ID(ai_exported), NULL);
            }
        }
    }
    render(view);
}

static void changed(uint32_t events, void *context)
{
    (void)events;
    if (current == context) process(page());
}

void ui_ai_settings_init(void) { ui_owner = rt_thread_self(); }

bool epd_ai_select_service(epd_service_t *owner)
{
    if (rt_interrupt_get_nest() || !ui_owner || rt_thread_self() != ui_owner || selecting ||
        storage_changing() || ui_shell_modal_visible() || (current && current->popup)) return false;
    char app[sizeof(selecting_app)] = {0};
    if (!epd_service_identity(owner, app, sizeof(app)) || !app[0]) return false;
    memcpy(selecting_app, app, sizeof(selecting_app)); selecting = true;
    if (!ui_navigation_open(UI_PAGE_AI_SELECT)) { selecting = false; wipe(selecting_app, sizeof(selecting_app)); return false; }
    return true;
}
RTM_EXPORT(epd_ai_select_service);

epd_ai_error_t epd_ai_authorize_service(epd_service_t *owner, uint32_t *ticket)
{
    if (!ticket) return EPD_AI_INVALID;
    *ticket=0;
    if (rt_interrupt_get_nest() || !ui_owner || rt_thread_self()!=ui_owner || storage_changing()) return EPD_AI_BUSY;
    char app[32]={0};
    if (!epd_service_identity(owner,app,sizeof(app)) || !app[0]) return EPD_AI_INVALID;
    epd_ai_error_t e=ai_settings_start();
    if(e) return e;
    ai_settings_snapshot_t *snapshot=epd_app_alloc(sizeof(*snapshot),EPD_APP_PSRAM);
    ai_settings_job_t *job=epd_app_alloc(sizeof(*job),EPD_APP_PSRAM);
    if(!snapshot || !job){epd_app_free(snapshot);epd_app_free(job);return EPD_AI_NO_MEMORY;}
    e=ai_settings_snapshot(snapshot); int selected=-1;
    if(!e && !snapshot->initialized)e=snapshot->initialization_error?snapshot->initialization_error:EPD_AI_BUSY;
    if(!e)for(size_t i=0;i<snapshot->profile_count;++i){
        epd_ai_profile_t *p=&snapshot->profiles[i];if(!p->enabled)continue;
        for(size_t j=0;j<p->model_count;++j)if(p->models[j].capabilities&EPD_AI_CAP_TEXT){
            if(selected<0 || !strcmp(p->id,snapshot->default_id))selected=(int)i;break;
        }
    }
    if(!e && selected<0)e=EPD_AI_NOT_FOUND;
    if(!e){
        memset(job,0,sizeof(*job));job->operation=AI_SETTINGS_GRANT;
        strcpy(job->app_id,app);strcpy(job->profile_id,snapshot->profiles[selected].id);
        e=ai_settings_submit(job,ticket);
    }
    epd_app_free(job);epd_app_free(snapshot);return e;
}
RTM_EXPORT(epd_ai_authorize_service);

epd_ai_error_t epd_ai_authorization_poll(uint32_t ticket)
{
    if(rt_interrupt_get_nest() || !ui_owner || rt_thread_self()!=ui_owner)return EPD_AI_INVALID;
    ai_settings_result_t result={0};epd_ai_error_t e=ai_settings_poll(ticket,&result);
    if(e)return e;
    return result.operation==AI_SETTINGS_GRANT?result.error:EPD_AI_INVALID;
}
RTM_EXPORT(epd_ai_authorization_poll);

void ui_ai_settings_create(lv_obj_t *screen)
{
    ai_view_t *view = epd_app_alloc(sizeof(*view), EPD_APP_PSRAM);
    if (!view) { centered_label_i18n(screen, LV_EXT_STR_ID(platform_no_memory), MARGIN, 300, CONTENT_WIDTH, ui_font_settings_body()); return; }
    memset(view, 0, sizeof(*view)); current->feature = view;
    view->selector = current->id == UI_PAGE_AI_SELECT; view->redraw = true;
    if (view->selector) memcpy(view->app, selecting_app, sizeof(view->app));
    view->title = label_create(screen, LV_EXT_STR_GET(title_id(view)), SETTINGS_TITLE_X, SETTINGS_TITLE_Y,
                               WIDTH - MARGIN - SETTINGS_TITLE_X, ui_font_settings_title());
    current->page_title = view->title;
    view->body = lv_obj_create(screen); epd_obj_init(view->body);
    view->list = ui_settings_list_create(view->body, ui_font_settings_body(), ui_font_settings_value(), selected, current);
    epd_app_ui_listen(screen, EPD_SERVICE_UI_AI | EPD_SERVICE_UI_DISPLAY |
                      EPD_SERVICE_UI_SETTINGS | EPD_SERVICE_UI_STORAGE, changed, current);
    process(view);
}

void ui_ai_settings_process(void)
{
    ai_view_t *view = page();
    if (!view || !current->foreground || current->popup) return;
    if (view->ticket || view->import_pending || view->candidate_id) {
        process(view);
        return;
    }
    if (!lv_refreshing_done()) return;
    int32_t bottom = LV_MIN(ui_shell_content_bottom(), lv_obj_get_height(current->screen));
    if (view->redraw || view->locale != epd_locale_revision() || view->scale != epd_ui_scale_revision() ||
        view->bottom != bottom || view->width != lv_obj_get_width(current->screen))
        render(view);
}

void ui_ai_settings_restore_focus(void)
{
    ai_view_t *view = page();
    if (!view || current->popup) return;
    ui_settings_list_set_group(view->list, current->group);
}

void ui_ai_settings_resume(void)
{
    ai_view_t *view = page(); if (!view) return;
    view->redraw = true; process(view);
}

void ui_ai_settings_pause(void)
{
    ai_view_t *view = page(); if (!view) return;
    discard_import(view);
    if (view->confirmation == A_IMPORT || view->confirmation == A_EXPORT) view->card_session = 0;
    if (view->ticket && view->job.operation == AI_SETTINGS_TEST) ai_settings_cancel(view->ticket);
}

void ui_ai_settings_stop(void)
{
    ai_view_t *view = page();
    if (current && current->id == UI_PAGE_AI_SELECT) { selecting = false; wipe(selecting_app, sizeof(selecting_app)); }
    if (!view) return;
    discard_import(view);
    files_picker_cancel(current->screen);
    if (view->ticket && view->job.operation == AI_SETTINGS_TEST) ai_settings_cancel(view->ticket);
    epd_app_ui_listen(current->screen, 0, NULL, NULL);
    if (view->list) ui_settings_list_destroy(view->list);
    wipe(view, sizeof(*view)); epd_app_free(view); current->feature = NULL;
}

static bool confirmed(ai_view_t *view)
{
    if (!current->popup || current->popup_serial != view->confirmation_serial) return true;
    int action = view->confirmation; view->confirmation = 0; popup_close();
    switch (action) {
    case A_DELETE: submit(view, AI_SETTINGS_REMOVE); break;
    case A_IMPORT:
        if (!view->candidate_id || !storage_session_valid(STORAGE_SD, view->card_session)) {
            discard_import(view); show_error(view, EPD_AI_CANCELLED);
        } else if (!submit(view, AI_SETTINGS_IMPORT)) {
            discard_import(view);
        }
        break;
    case A_EXPORT:
        if (!storage_session_valid(STORAGE_SD, view->card_session)) show_error(view, EPD_AI_CANCELLED);
        else submit(view, AI_SETTINGS_EXPORT);
        break;
    case A_GRANTS: submit(view, AI_SETTINGS_REVOKE); break;
    case A_PROFILE: submit(view, AI_SETTINGS_GRANT); break;
    case A_TEST: submit(view, AI_SETTINGS_TEST); break;
    default: break;
    }
    view->redraw = true; render(view); return true;
}

bool ui_ai_settings_action(int *target)
{
    ai_view_t *view = page(); if (!view || !target) return false;
    int key = *target;
    if (key == A_CONFIRM) return confirmed(view);
    if (current->popup) {
        if (key == POPUP_CLOSE || key == NAV_BACK) {
            popup_close();
            if (view->candidate_id || view->confirmation == A_IMPORT) discard_import(view);
            view->confirmation = 0;
            view->redraw = true;
            render(view);
            return true;
        }
        return false;
    }
    if (key == NAV_BACK) {
        if (view->mode == V_LIST) { ui_ai_settings_pause(); return false; }
        if (locked(view)) return true;
        view->mode = view->mode == V_MODELS ? V_EDIT : V_LIST;
        view->redraw = true; render(view); return true;
    }
    if (!service_allowed() || locked(view)) return true;
    bool eval = epd_eval_is_active();
    epd_ai_profile_t *p = &view->draft.public;
    if (key >= A_PROFILE && key < A_PROFILE + (int)view->snapshot.profile_count && view->mode == V_LIST) {
        epd_ai_profile_t *chosen = &view->snapshot.profiles[key - A_PROFILE];
        snprintf(view->selected_id, sizeof(view->selected_id), "%s", chosen->id);
        if (view->selector) {
            if (chosen->enabled && chosen->model_count) confirm(view, A_PROFILE, LV_EXT_STR_ID(ai_grant_confirm), chosen->name);
        } else {
            epd_ai_error_t error = ai_settings_profile_get(chosen->id, &view->draft, &view->has_secret);
            if (error) show_error(view, error);
            else view->mode = V_EDIT;
        }
    } else if (key >= A_MODEL && key < A_MODEL + (int)p->model_count && view->mode == V_MODELS) {
        unsigned idx = (unsigned)(key - A_MODEL);
        if (eval) {
            if (epd_eval_ai_set_selected_model(p->id, p->models[idx].id)) {
                reload_edit(view);
                refresh_service(view);
            }
        } else if (idx > 0) {
            epd_ai_model_t picked = p->models[idx];
            memmove(p->models + 1, p->models, idx * sizeof(picked));
            p->models[0] = picked;
            if (!submit(view, AI_SETTINGS_SAVE_PROFILE)) reload_edit(view);
        }
        view->mode = V_EDIT;
    } else if (!eval && key >= A_GRANT && key < A_GRANT + (int)view->snapshot.grant_count && view->mode == V_GRANTS) {
        ai_grant_t *grant = &view->snapshot.grants[key - A_GRANT];
        snprintf(view->app, sizeof(view->app), "%s", grant->app);
        snprintf(view->selected_id, sizeof(view->selected_id), "%s", grant->profile);
        confirm(view, A_GRANTS, LV_EXT_STR_ID(ai_revoke_confirm), grant->app);
    } else switch (key) {
    case A_PORTAL:
        if (eval || view->selector) break;
        ui_ai_settings_pause();
        if (oobe_blocks_apps()) {
            if (!ui_navigation_back()) popup_open_i18n(LV_EXT_STR_ID(platform_back_failed), NULL);
            return true;
        }
        portal_page_set_tab("ai");
        *target = UI_PAGE_PORTAL;
        return false;
    case A_ENABLED:
        if (!eval) {
            p->enabled = !p->enabled;
            if (!submit(view, AI_SETTINGS_SAVE_PROFILE)) reload_edit(view);
        }
        break;
    case A_DEFAULT:
        if (eval) {
            if (epd_eval_ai_set_default_id(p->is_default ? "" : p->id)) {
                p->is_default = !p->is_default;
                refresh_service(view);
            }
        } else {
            if (!submit(view, AI_SETTINGS_DEFAULT)) reload_edit(view);
        }
        break;
    case A_MODELS: view->mode = V_MODELS; break;
    case A_DELETE:
        if (!eval) confirm(view, A_DELETE, LV_EXT_STR_ID(ai_delete_confirm), p->name);
        break;
    case A_IMPORT:
        if (eval || view->selector || oobe_blocks_apps()) return true;
        if (!files_picker_open_json(imported, view)) show_error(view, EPD_AI_BUSY);
        return true;
    case A_EXPORT:
        if (eval || view->selector || oobe_blocks_apps()) break;
        view->card_session = storage_card_session();
        confirm(view, A_EXPORT, LV_EXT_STR_ID(ai_export_confirm), AI_EXPORT_FILE);
        break;
    case A_TEST:
        if (!p->model_count) show_error(view, EPD_AI_INVALID);
        else if (!view->ticket) confirm(view, A_TEST, LV_EXT_STR_ID(ai_test_confirm), p->models[0].id);
        break;
    case A_CANCEL_TEST:
        if (view->ticket && view->job.operation == AI_SETTINGS_TEST) {
            ai_settings_cancel(view->ticket); view->cancelling = true;
        }
        break;
    case A_GRANTS: if (!eval && !view->selector) view->mode = V_GRANTS; break;
    case A_RELOAD: submit(view, AI_SETTINGS_RELOAD); break;
    default: return false;
    }
    view->redraw = true; render(view); return true;
}
