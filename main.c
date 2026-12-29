#include <SDL3/SDL.h>
#include <windows.h>
#include <shellapi.h>
#include <objbase.h>

#define TITLE       "PaperSearch"
#define MAX_APPS    256
#define MAX_QUERY   64
#define MAX_RESULTS 6
#define WIN_W       900
#define ROW_H       60
#define ICON_PX     48
#define TEXT_SCALE  3.0f              /* built-in 8-bit font: 8 px x this */
#define BG_ALPHA    0.5f              /* background only; 1.0 = solid */
#define RADIUS      21.0f             /* corner roundness */
#define BORDER      4.0f              /* border thickness */
#define HOVER_GROW  0.2f              /* 0.2 = icon and name grow 20% */
#define SPEED       18.0f             /* higher = snappier animation */
#define START_WITH_WINDOWS 1          /* 0 = remove from startup */
#define MAX_H       (ROW_H * (MAX_RESULTS + 1))
#define WM_APP_SHOW (WM_APP + 1)

typedef struct {
    const char *name;
    const char *path;
    const char *icon_path;   /* optional third field in apps.txt */
    SDL_Texture *icon;
    bool icon_tried;
} App;

static App apps[MAX_APPS];
static int app_count;
static char *app_data;
static SDL_Time apps_modified = -1;
static int results[MAX_RESULTS];
static int result_count;
static int selected = -1;   /* -1 = nothing highlighted */
static char query[MAX_QUERY];

/* Animated values; each one eases toward its target. */
static float win_h = ROW_H, highlight_y, fade;
static float hover[MAX_RESULTS];

static SDL_Window *window;
static HWND hwnd;
static HDC canvas_dc;
static HBITMAP canvas_bmp;
static Uint32 *pixels;
static Uint32 show_event;

static void free_apps(void)
{
    for (int i = 0; i < app_count; i++) {
        SDL_DestroyTexture(apps[i].icon);
    }
    SDL_memset(apps, 0, sizeof apps);
    app_count = 0;
    SDL_free(app_data);
    app_data = NULL;
}

/* Reads apps.txt (next to the exe), only when it has changed.
   Each line: Name|path or Name|path|icon file */
static void load_apps(void)
{
    char file[1024];
    SDL_snprintf(file, sizeof file, "%sapps.txt", SDL_GetBasePath());

    SDL_PathInfo info;
    SDL_Time modified = SDL_GetPathInfo(file, &info) ? info.modify_time : 0;
    if (modified == apps_modified) return;
    apps_modified = modified;

    free_apps();
    app_data = SDL_LoadFile(file, NULL);
    if (!app_data) return;

    char *next = app_data;
    if (SDL_strncmp(next, "\xEF\xBB\xBF", 3) == 0) next += 3;
    while (next && *next && app_count < MAX_APPS) {
        char *line = next;
        next = SDL_strchr(line, '\n');
        if (next) *next++ = '\0';
        char *cr = SDL_strchr(line, '\r');
        if (cr) *cr = '\0';

        char *sep = SDL_strchr(line, '|');
        if (line[0] == '#' || !sep) continue;
        *sep = '\0';
        apps[app_count].name = line;
        char *path = sep + 1;
        if (*path == '"') {
            path++;
            char *end = SDL_strchr(path, '"');
            if (end) SDL_memmove(end, end + 1, SDL_strlen(end));
        }
        apps[app_count].path = path;
        apps[app_count].icon_path = path;

        char *icon = SDL_strchr(path, '|');
        if (icon) {
            *icon++ = '\0';
            apps[app_count].icon_path = icon;
        }
        app_count++;
    }
}

static bool word_start(const char *name, const char *p)
{
    return p == name || p[-1] == ' ' || p[-1] == '-' || p[-1] == '_';
}

/* Fewest typos (wrong, missing, extra or swapped letters) needed to turn q
   into the start of text. */
static int typo_distance(const char *text, const char *q)
{
    int rows[3][MAX_QUERY];
    int m = (int)SDL_strlen(q);
    int best = m;

    for (int j = 0; j <= m; j++) rows[0][j] = j;

    for (int i = 1; i <= m + 2 && text[i - 1]; i++) {
        int *cur = rows[i % 3];
        int *prev = rows[(i + 2) % 3];
        int *prev2 = rows[(i + 1) % 3];
        int t = SDL_tolower((unsigned char)text[i - 1]);

        cur[0] = i;
        for (int j = 1; j <= m; j++) {
            int c = SDL_tolower((unsigned char)q[j - 1]);
            int d = prev[j - 1] + (t != c);
            d = SDL_min(d, prev[j] + 1);
            d = SDL_min(d, cur[j - 1] + 1);
            if (i > 1 && j > 1 &&
                t == SDL_tolower((unsigned char)q[j - 2]) &&
                c == SDL_tolower((unsigned char)text[i - 2]))
                d = SDL_min(d, prev2[j - 2] + 1);
            cur[j] = d;
        }
        best = SDL_min(best, cur[m]);
    }
    return best;
}

/* Higher is a closer match, -1 means no match.
   Order: name prefix > word prefix > substring > letters in order. */
static int exact_score(const char *name, const char *q)
{
    if (SDL_strncasecmp(name, q, SDL_strlen(q)) == 0)
        return 4000 - (int)SDL_strlen(name);

    const char *hit = SDL_strcasestr(name, q);
    if (hit)
        return (word_start(name, hit) ? 3000 : 2000) - (int)(hit - name);

    /* "hk" matches "Hollow Knight" */
    int total = 1000;
    for (const char *p = name; *q; p++, q++) {
        while (*p && SDL_tolower((unsigned char)*p) != SDL_tolower((unsigned char)*q)) {
            p++;
            total--;
        }
        if (!*p) return -1;
        if (word_start(name, p)) total += 20;
    }
    return total > 0 ? total : 0;
}

/* Typo matches always rank below the exact kinds above. */
static int score(const char *name, const char *q)
{
    int s = exact_score(name, q);
    if (s >= 0) return 1000 + s;

    size_t len = SDL_strlen(q);
    if (len < 3) return -1;
    int allowed = len < 5 ? 1 : 2;
    int best = allowed + 1;

    for (const char *p = name; *p; p++) {
        if (word_start(name, p))
            best = SDL_min(best, typo_distance(p, q));
    }
    return best <= allowed ? 500 - 100 * best : -1;
}

/* Keeps only the best MAX_RESULTS, sorted by score. */
static void search(void)
{
    int best[MAX_RESULTS];
    result_count = 0;
    selected = -1;
    if (!query[0]) return;

    for (int i = 0; i < app_count; i++) {
        int s = score(apps[i].name, query);
        if (s < 0) continue;

        int pos = result_count;
        while (pos > 0 && s > best[pos - 1]) pos--;
        if (pos == MAX_RESULTS) continue;

        if (result_count < MAX_RESULTS) result_count++;
        for (int j = result_count - 1; j > pos; j--) {
            best[j] = best[j - 1];
            results[j] = results[j - 1];
        }
        best[pos] = s;
        results[pos] = i;
    }
}

/* Only the bar when nothing is typed; rows drop down below it. */
static float target_height(void)
{
    int rows = 0;
    if (query[0] || !app_count)
        rows = result_count ? result_count : 1;
    return (float)(ROW_H * (rows + 1));
}

/* Gets the Windows icon of a file as a texture. NULL if there is none. */
static SDL_Texture *load_icon(SDL_Renderer *ren, const char *utf8)
{
    wchar_t name[1024], full[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8, -1, name, 1024))
        return NULL;
    /* Resolves short names such as mspaint.exe */
    if (!SearchPathW(NULL, name, NULL, 1024, full, NULL))
        return NULL;

    /* A full-size icon from the .exe or .ico; otherwise ask the shell. */
    HICON hicon = NULL;
    UINT id = 0;
    if (PrivateExtractIconsW(full, 0, ICON_PX, ICON_PX, &hicon, &id, 1, 0) != 1 || !hicon) {
        SHFILEINFOW info = { 0 };
        if (!SHGetFileInfoW(full, 0, &info, sizeof info,
                            SHGFI_ICON | SHGFI_LARGEICON) || !info.hIcon)
            return NULL;
        hicon = info.hIcon;
    }

    BITMAPINFO bmi = { 0 };
    bmi.bmiHeader.biSize = sizeof bmi.bmiHeader;
    bmi.bmiHeader.biWidth = ICON_PX;
    bmi.bmiHeader.biHeight = -ICON_PX;   /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = NULL;
    SDL_Texture *tex = NULL;
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);

    if (dc && bmp) {
        HGDIOBJ old = SelectObject(dc, bmp);
        SDL_memset(bits, 0, ICON_PX * ICON_PX * 4);
        DrawIconEx(dc, 0, 0, hicon, ICON_PX, ICON_PX, 0, NULL, DI_NORMAL);
        GdiFlush();

        /* Very old icons have no alpha channel: make drawn pixels solid. */
        Uint32 *px = bits, alpha = 0;
        for (int i = 0; i < ICON_PX * ICON_PX; i++) alpha |= px[i] >> 24;
        if (!alpha)
            for (int i = 0; i < ICON_PX * ICON_PX; i++)
                if (px[i]) px[i] |= 0xFF000000u;

        SDL_Surface *surf = SDL_CreateSurfaceFrom(ICON_PX, ICON_PX,
                                SDL_PIXELFORMAT_ARGB8888, bits, ICON_PX * 4);
        if (surf) {
            tex = SDL_CreateTextureFromSurface(ren, surf);
            if (tex) SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
            SDL_DestroySurface(surf);
        }
        SelectObject(dc, old);
    }
    if (bmp) DeleteObject(bmp);
    if (dc) DeleteDC(dc);
    DestroyIcon(hicon);
    return tex;
}

/* Moves *value toward target. Returns true while still moving. */
static bool ease(float *value, float target, float step, float close_enough)
{
    *value += (target - *value) * step;
    if (SDL_fabsf(target - *value) < close_enough) {
        *value = target;
        return false;
    }
    return true;
}

static bool animate(float dt)
{
    float step = 1.0f - SDL_expf(-SPEED * dt);
    bool moving = false;

    moving |= ease(&win_h, target_height(), step, 0.5f);
    /* Appear directly on the first row picked, then slide between rows. */
    static bool was_selected;
    if (selected >= 0) {
        if (!was_selected) highlight_y = (selected + 1) * ROW_H;
        moving |= ease(&highlight_y, (selected + 1) * ROW_H, step, 0.25f);
    }
    was_selected = selected >= 0;
    moving |= ease(&fade, 1.0f, step, 0.01f);
    for (int i = 0; i < MAX_RESULTS; i++)
        moving |= ease(&hover[i], i == selected ? 1.0f : 0.0f, step, 0.01f);
    return moving;
}

static bool launch(const App *app)
{
    wchar_t path[1024], dir[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, app->path, -1, path, 1024))
        return false;

    /* Many games only work when started from their own folder. */
    const wchar_t *start_dir = NULL;
    if (!wcsstr(path, L"://")) {
        wcscpy(dir, path);
        wchar_t *slash = wcsrchr(dir, L'\\');
        if (slash) {
            *slash = L'\0';
            start_dir = dir;
        }
    }

    HINSTANCE r = ShellExecuteW(NULL, L"open", path, NULL, start_dir,
                                SW_SHOWNORMAL);
    return (INT_PTR)r > 32;
}

/* Paints the rounded background, highlight and border, pixel by pixel.
   Windows wants the colours multiplied by their alpha. */
static void paint_background(int h)
{
    int hl_top = (int)(highlight_y + 0.5f);

    for (int y = 0; y < h; y++) {
        bool hl = selected >= 0 && y >= hl_top && y < hl_top + ROW_H;

        for (int x = 0; x < WIN_W; x++) {
            /* d = distance from the rounded edge, negative inside */
            float qx = SDL_fabsf(x + 0.5f - WIN_W / 2.0f) - (WIN_W / 2.0f - RADIUS);
            float qy = SDL_fabsf(y + 0.5f - h / 2.0f) - (h / 2.0f - RADIUS);
            float ox = SDL_max(qx, 0.0f), oy = SDL_max(qy, 0.0f);
            float d = SDL_sqrtf(ox * ox + oy * oy)
                    + SDL_min(SDL_max(qx, qy), 0.0f) - RADIUS;

            float inside = SDL_clamp(0.5f - d, 0.0f, 1.0f);        /* smooth edge */
            float edge = SDL_clamp(d + BORDER + 0.5f, 0.0f, 1.0f); /* border mix */

            /* paper grain: a small fixed speckle per pixel */
            Uint32 n = (Uint32)x * 374761393u + (Uint32)y * 668265263u;
            n = (n ^ (n >> 13)) * 1274126177u;
            float grain = (float)((n >> 24) % 15) - 7.0f;
            float r = 242, g = 232, b = 208, alpha = BG_ALPHA;
            if (hl) {
                r = 232; g = 205; b = 150; alpha = 1.0f;   /* solid */
                if (x < 12) { r = 170; g = 90; b = 60; }  /* accent bar */
            }
            r += grain;
            g += grain;
            b += grain;
            /* second thin line just inside the border */
            float line = SDL_clamp(1.2f - SDL_fabsf(d + BORDER + 5.0f), 0.0f, 1.0f) * 0.6f;
            r += (140 - r) * line;
            g += (110 - g) * line;
            b += (74 - b) * line;
            alpha += (1.0f - alpha) * line;
            r += (92 - r) * edge;                /* border colour */
            g += (62 - g) * edge;
            b += (38 - b) * edge;
            alpha = (alpha + (1.0f - alpha) * edge) * inside;

            pixels[y * WIN_W + x] =
                (Uint32)(alpha * 255 + 0.5f) << 24 |
                (Uint32)(r * alpha + 0.5f) << 16 |
                (Uint32)(g * alpha + 0.5f) << 8 |
                (Uint32)(b * alpha + 0.5f);
        }
    }
}

/* Shows the image with per-pixel transparency and resizes the window. */
static void present(int h)
{
    /* SDL holds a non-resizable window at the size it knows about,
       so it has to be told about every new height. */
    static int shown_h = ROW_H;
    if (h != shown_h) {
        SDL_SetWindowSize(window, WIN_W, h);
        shown_h = h;
    }

    POINT src = { 0, 0 };
    SIZE size = { WIN_W, h };
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, (BYTE)(fade * 255), AC_SRC_ALPHA };
    UpdateLayeredWindow(hwnd, NULL, NULL, &size, canvas_dc, &src, 0,
                        &blend, ULW_ALPHA);
}

static SDL_Renderer *create_canvas(SDL_Window *win)
{
    window = win;
    hwnd = SDL_GetPointerProperty(SDL_GetWindowProperties(win),
                                  SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                      GetWindowLongPtrW(hwnd, GWL_EXSTYLE) | WS_EX_LAYERED);

    BITMAPINFO bmi = { 0 };
    bmi.bmiHeader.biSize = sizeof bmi.bmiHeader;
    bmi.bmiHeader.biWidth = WIN_W;
    bmi.bmiHeader.biHeight = -MAX_H;   /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = NULL;
    canvas_dc = CreateCompatibleDC(NULL);
    canvas_bmp = CreateDIBSection(canvas_dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!canvas_bmp) return NULL;
    SelectObject(canvas_dc, canvas_bmp);
    pixels = bits;

    SDL_Surface *surf = SDL_CreateSurfaceFrom(WIN_W, MAX_H,
                            SDL_PIXELFORMAT_ARGB8888, bits, WIN_W * 4);
    SDL_Renderer *ren = surf ? SDL_CreateSoftwareRenderer(surf) : NULL;
    return ren;
}

/* 8-bit text with a light outline. y is the vertical centre.
   t goes from 0 (normal) to 1 (hovered: bigger and blue). */
static void draw_text(SDL_Renderer *ren, const char *text, float x, float y, float t)
{
    float scale = TEXT_SCALE * (1.0f + HOVER_GROW * t);
    SDL_SetRenderScale(ren, scale, scale);
    x /= scale;
    y = y / scale - 4;                 /* the font is 8 units tall */

    SDL_SetRenderDrawColor(ren, 255, 250, 236, 255);
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++)
            SDL_RenderDebugText(ren, x + dx * 0.5f + (dx > 0 ? 0.5f : 0),
                                y + dy * 0.5f, text);

    SDL_SetRenderDrawColor(ren, (Uint8)(24 + (20 - 24) * t),
                           (Uint8)(18 + (80 - 18) * t),
                           (Uint8)(12 + (200 - 12) * t), 255);
    SDL_RenderDebugText(ren, x, y, text);
    SDL_RenderDebugText(ren, x + 0.5f, y, text);   /* bold */

    SDL_SetRenderScale(ren, 1.0f, 1.0f);
}

static void draw(SDL_Renderer *ren)
{
    int h = (int)(win_h + 0.5f);
    paint_background(h);

    /* Keep rows from spilling outside while the window is still growing. */
    SDL_Rect clip = { 0, 0, WIN_W, h };
    SDL_SetRenderClipRect(ren, &clip);

    char prompt[MAX_QUERY + 4];
    SDL_snprintf(prompt, sizeof prompt, "> %s_", query);
    draw_text(ren, prompt, 30, ROW_H / 2, 0);
    if (h > ROW_H) {
        SDL_FRect rule = { 18, ROW_H - 2, WIN_W - 36, 2 };
        SDL_SetRenderDrawColor(ren, 92, 62, 38, 255);
        SDL_RenderFillRect(ren, &rule);
    }

    for (int i = 0; i < result_count; i++) {
        App *app = &apps[results[i]];
        float y = (float)(i + 1) * ROW_H;
        float t = hover[i];

        /* Made the first time an app is shown, then kept. */
        if (!app->icon_tried) {
            app->icon = load_icon(ren, app->icon_path);
            app->icon_tried = true;
        }
        if (app->icon) {
            float size = ICON_PX * (1.0f + HOVER_GROW * t);
            SDL_FRect dst = { 24 + ICON_PX / 2 - size / 2, y + ROW_H / 2 - size / 2,
                              size, size };
            SDL_RenderTexture(ren, app->icon, NULL, &dst);
        }
        draw_text(ren, app->name, 90, y + ROW_H / 2, t);
    }
    if ((query[0] && result_count == 0) || !app_count)
        draw_text(ren, app_count ? "No match" : "apps.txt is empty or missing",
                  30, ROW_H * 1.5f, 0);

    SDL_RenderPresent(ren);   /* finishes SDL's drawing into the image */
    present(h);
}

/* Which result is under the mouse, or -1. Row 0 of the window is the bar. */
static int row_at(float y)
{
    int row = (int)y / ROW_H - 1;
    return y >= ROW_H && row < result_count ? row : -1;
}

static void hide_search(void)
{
    SDL_HideWindow(window);
}

static void show_search(SDL_Renderer *ren)
{
    load_apps();               /* picks up edits to apps.txt */
    query[0] = '\0';
    search();
    SDL_memset(hover, 0, sizeof hover);
    win_h = ROW_H;
    fade = 0;

    /* Upper part of whichever screen the mouse is on. */
    float mx, my;
    SDL_GetGlobalMouseState(&mx, &my);
    SDL_Point mouse = { (int)mx, (int)my };
    SDL_Rect screen;
    if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForPoint(&mouse), &screen))
        SDL_SetWindowPosition(window, screen.x + (screen.w - WIN_W) / 2,
                              screen.y + screen.h / 4);

    draw(ren);                 /* draw first so nothing stale flashes */
    SDL_ShowWindow(window);
    SDL_RaiseWindow(window);
    SetForegroundWindow(hwnd);
    SDL_StartTextInput(window);
}

/* With nothing highlighted, Enter opens the closest match. */
static void open_selected(void)
{
    const App *app = &apps[results[selected < 0 ? 0 : selected]];
    bool ok = launch(app);
    hide_search();
    if (!ok)
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Launch failed", app->path, NULL);
}

/* Sees raw Windows messages; turns the hotkey into an SDL event. */
static bool SDLCALL on_windows_message(void *userdata, MSG *msg)
{
    (void)userdata;
    if (msg->message == WM_HOTKEY || msg->message == WM_APP_SHOW) {
        SDL_Event e = { 0 };
        e.type = show_event;
        e.user.code = msg->message == WM_HOTKEY;   /* 1 = may also hide */
        SDL_PushEvent(&e);
    }
    return true;
}

static void set_startup(void)
{
    const wchar_t *key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    if (START_WITH_WINDOWS) {
        wchar_t exe[MAX_PATH], command[MAX_PATH + 32];
        DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
        if (!n || n >= MAX_PATH) return;
        wsprintfW(command, L"\"%s\" --background", exe);
        RegSetKeyValueW(HKEY_CURRENT_USER, key, L"PaperSearch", REG_SZ, command,
                        (DWORD)((wcslen(command) + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, key, L"PaperSearch");
    }
}

int main(int argc, char **argv)
{
    bool background = argc > 1 && SDL_strcmp(argv[1], "--background") == 0;

    /* Only one copy runs. Starting it again just opens the search. */
    CreateMutexW(NULL, FALSE, L"Local\\PaperSearchRunning");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(NULL, L"PaperSearch");
        if (other && !background) {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(other, WM_APP_SHOW, 0, 0);
        }
        return 0;
    }

    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    SDL_Renderer *ren = NULL;

    if (!SDL_Init(SDL_INIT_VIDEO) ||
        !(window = SDL_CreateWindow(TITLE, WIN_W, ROW_H,
                                    SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALWAYS_ON_TOP |
                                    SDL_WINDOW_UTILITY | SDL_WINDOW_HIDDEN)) ||
        !(ren = create_canvas(window))) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, TITLE, SDL_GetError(), NULL);
        SDL_Quit();
        return 1;
    }

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);   /* needed for icons */
    show_event = SDL_RegisterEvents(1);
    SDL_SetWindowsMessageHook(on_windows_message, NULL);

    if (!RegisterHotKey(hwnd, 1, MOD_ALT | MOD_NOREPEAT, VK_SPACE) &&
        !RegisterHotKey(hwnd, 1, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_SPACE))
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, TITLE,
            "Alt+Space and Ctrl+Alt+Space are both used by another program.", NULL);
    set_startup();

    if (!background) show_search(ren);

    bool running = true;
    bool moving = false;
    Uint64 last = SDL_GetTicks();
    SDL_Event e;

    while (running) {
        /* Hidden or still: sleep until something happens. */
        bool got = SDL_WaitEventTimeout(&e, moving ? 16 : -1);

        while (got && running) {
            bool visible = !(SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN);

            if (e.type == show_event) {
                if (visible && e.user.code) hide_search();
                else show_search(ren);
            } else if (e.type == SDL_EVENT_QUIT) {
                running = false;
            } else if (visible) switch (e.type) {
            case SDL_EVENT_WINDOW_FOCUS_LOST:      /* clicked somewhere else */
                hide_search();
                break;

            case SDL_EVENT_TEXT_INPUT:
                for (const char *p = e.text.text; *p; p++) {
                    size_t len = SDL_strlen(query);
                    if (*p >= 32 && *p < 127 && len < MAX_QUERY - 1) {
                        query[len] = *p;
                        query[len + 1] = '\0';
                    }
                }
                search();
                break;

            case SDL_EVENT_MOUSE_MOTION:
                selected = row_at(e.motion.y);     /* -1 when not on a row */
                break;

            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                selected = -1;
                break;

            case SDL_EVENT_MOUSE_BUTTON_UP: {
                int row = row_at(e.button.y);
                if (e.button.button == SDL_BUTTON_LEFT && row >= 0) {
                    selected = row;
                    open_selected();
                }
                break;
            }

            case SDL_EVENT_KEY_DOWN:
                if (e.key.key == SDLK_ESCAPE) {
                    if (e.key.mod & SDL_KMOD_SHIFT) running = false;   /* quit */
                    else hide_search();
                } else if (e.key.key == SDLK_BACKSPACE && query[0]) {
                    query[SDL_strlen(query) - 1] = '\0';
                    search();
                } else if (e.key.key == SDLK_DOWN && result_count) {
                    selected = (selected + 1) % result_count;
                } else if (e.key.key == SDLK_UP && result_count) {
                    selected = selected <= 0 ? result_count - 1 : selected - 1;
                } else if (e.key.key == SDLK_RETURN && result_count) {
                    open_selected();
                }
                break;
            }
            got = SDL_PollEvent(&e);
        }

        if (!running || (SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN)) {
            moving = false;
            continue;
        }
        Uint64 now = SDL_GetTicks();
        float dt = moving ? (now - last) / 1000.0f : 0.016f;
        last = now;

        moving = animate(SDL_min(dt, 0.05f));
        draw(ren);
    }

    UnregisterHotKey(hwnd, 1);
    free_apps();
    CoUninitialize();
    SDL_DestroyRenderer(ren);
    DeleteDC(canvas_dc);
    DeleteObject(canvas_bmp);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}