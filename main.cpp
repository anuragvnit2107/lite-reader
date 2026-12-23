// LiteReader: a small PDF reader (MuPDF + Dear ImGui + DirectX 11)
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <d3d11.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>
#include <cmath>
#include <cstdio>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include <mupdf/fitz.h>
#include "logo_data.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

// ---------------------------------------------------------------- DirectX
static ID3D11Device* g_dev;
static ID3D11DeviceContext* g_dc;
static IDXGISwapChain* g_swap;
static ID3D11RenderTargetView* g_rtv;
static ID3D11BlendState* g_multiply;
static UINT g_resizeW, g_resizeH;
static std::wstring g_pendingFile;
static ID3D11ShaderResourceView* g_logo = nullptr;
static HWND g_hwnd = nullptr;

static void create_target()
{
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(g_swap->GetBuffer(0, IID_PPV_ARGS(&back)))) {
        g_dev->CreateRenderTargetView(back, nullptr, &g_rtv);
        back->Release();
    }
}

static bool init_d3d(HWND hwnd)
{
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    D3D_FEATURE_LEVEL got;
    const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        want, 2, D3D11_SDK_VERSION, &sd, &g_swap, &g_dev, &got, &g_dc);
    if (FAILED(hr))
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            want, 2, D3D11_SDK_VERSION, &sd, &g_swap, &g_dev, &got, &g_dc);
    if (FAILED(hr)) return false;
    create_target();

    // Multiply blend: result = filter colour * pixel. White turns warm, black stays black.
    D3D11_BLEND_DESC b = {};
    b.RenderTarget[0].BlendEnable = TRUE;
    b.RenderTarget[0].SrcBlend = D3D11_BLEND_DEST_COLOR;
    b.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
    b.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    b.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    b.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    b.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    b.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    g_dev->CreateBlendState(&b, &g_multiply);
    return true;
}

// Uploads the embedded logo pixels as a GPU texture
static void create_logo()
{
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = LOGO_W;
    d.Height = LOGO_H;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data = {};
    data.pSysMem = LOGO_RGBA;
    data.SysMemPitch = LOGO_W * 4;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture2D(&d, &data, &tex))) {
        g_dev->CreateShaderResourceView(tex, nullptr, &g_logo);
        tex->Release();
    }
}

static void multiply_callback(const ImDrawList*, const ImDrawCmd*)
{
    const float f[4] = { 0, 0, 0, 0 };
    g_dc->OMSetBlendState(g_multiply, f, 0xffffffff);
}

// ---------------------------------------------------------------- Document
struct Tex { ID3D11ShaderResourceView* view = nullptr; float zoom = 0; };
struct OutlineItem { std::string title; int page; int depth; };

static fz_context* ctx;
static fz_document* doc;
static std::vector<ImVec2> sizes;          // page sizes in PDF points
static std::map<int, Tex> pages, thumbs;   // only what is near the screen
static std::vector<OutlineItem> outline;
static std::string fileName = "Open a PDF (Ctrl+O)";

static void release(std::map<int, Tex>& cache)
{
    for (auto& p : cache) if (p.second.view) p.second.view->Release();
    cache.clear();
}

static void evict(std::map<int, Tex>& cache, int first, int last)
{
    for (auto it = cache.begin(); it != cache.end();) {
        if (it->first < first || it->first > last) {
            if (it->second.view) it->second.view->Release();
            it = cache.erase(it);
        } else ++it;
    }
}

// Page -> MuPDF pixels -> GPU texture
static ID3D11ShaderResourceView* render_page(int n, float zoom)
{
    fz_page* page = nullptr;
    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    ID3D11ShaderResourceView* view = nullptr;
    fz_var(page);
    fz_var(pix);
    fz_var(dev);
    fz_var(view);

    fz_try(ctx) {
        page = fz_load_page(ctx, doc, n);
        fz_rect r = fz_bound_page(ctx, page);
        sizes[n] = ImVec2(r.x1 - r.x0, r.y1 - r.y0);
        float longest = std::max(sizes[n].x, sizes[n].y);
        zoom = std::min(zoom, 4096.0f / std::max(longest, 1.0f));   // cap memory per page
        fz_matrix m = fz_scale(zoom, zoom);
        fz_irect box = fz_round_rect(fz_transform_rect(r, m));
        pix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), box, nullptr, 1);
        fz_clear_pixmap_with_value(ctx, pix, 0xff);
        dev = fz_new_draw_device(ctx, fz_identity, pix);
        fz_run_page(ctx, page, dev, m, nullptr);
        fz_close_device(ctx, dev);

        D3D11_TEXTURE2D_DESC d = {};
        d.Width = fz_pixmap_width(ctx, pix);
        d.Height = fz_pixmap_height(ctx, pix);
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data = {};
        data.pSysMem = fz_pixmap_samples(ctx, pix);
        data.SysMemPitch = (UINT)fz_pixmap_stride(ctx, pix);
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(g_dev->CreateTexture2D(&d, &data, &tex))) {
            g_dev->CreateShaderResourceView(tex, nullptr, &view);
            tex->Release();
        }
    }
    fz_always(ctx) {
        fz_drop_device(ctx, dev);
        fz_drop_pixmap(ctx, pix);
        fz_drop_page(ctx, page);
    }
    fz_catch(ctx) fz_report_error(ctx);
    return view;
}

static std::string utf8(const wchar_t* w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return "";
    std::string s(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

static void add_outline(fz_outline* o, int depth)
{
    for (; o && depth < 16; o = o->next) {
        int p = fz_page_number_from_location(ctx, doc, o->page);
        outline.push_back({ o->title ? o->title : "(untitled)", p, depth });
        add_outline(o->down, depth + 1);
    }
}

static bool open_document(HWND hwnd, const std::wstring& file)
{
    std::string path = utf8(file.c_str());
    fz_document* next = nullptr;
    int count = 0;
    ImVec2 first(595, 842);
    fz_var(next);
    fz_var(count);

    fz_try(ctx) {
        next = fz_open_document(ctx, path.c_str());
        if (fz_needs_password(ctx, next))
            fz_throw(ctx, FZ_ERROR_GENERIC, "Password-protected files are not supported yet");
        count = fz_count_pages(ctx, next);
        if (count < 1)
            fz_throw(ctx, FZ_ERROR_GENERIC, "This file has no pages");
        fz_page* p = fz_load_page(ctx, next, 0);
        fz_rect r = fz_bound_page(ctx, p);
        first = ImVec2(r.x1 - r.x0, r.y1 - r.y0);
        fz_drop_page(ctx, p);
    }
    fz_catch(ctx) {
        fz_drop_document(ctx, next);
        MessageBoxA(hwnd, fz_caught_message(ctx), "Cannot open file", MB_OK | MB_ICONERROR);
        return false;
    }

    release(pages);
    release(thumbs);
    outline.clear();
    fz_drop_document(ctx, doc);
    doc = next;
    sizes.assign(count, first);   // real size is filled in when a page is rendered

    fz_outline* o = nullptr;
    fz_var(o);
    fz_try(ctx) {
        o = fz_load_outline(ctx, doc);
        add_outline(o, 0);
    }
    fz_always(ctx) fz_drop_outline(ctx, o);
    fz_catch(ctx) fz_report_error(ctx);

    size_t slash = path.find_last_of("\\/");
    fileName = slash == std::string::npos ? path : path.substr(slash + 1);
    return true;
}

static std::wstring ask_file(HWND hwnd)
{
    wchar_t buf[2048] = L"";
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = L"PDF files\0*.pdf\0All files\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 2048;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&ofn) ? buf : L"";
}

// ---------------------------------------------------------------- UI state
static bool dark = false, showSidebar = true, fitWidth = true;
static int tab = 0;                 // 0 = thumbnails, 1 = outline
static float zoom = 1.5f;
static int current = 0;
static int jumpTo = -1;             // page to scroll to
static double zoomChanged = 0;
static float S = 1.0f;              // Windows display scaling

static bool filterOn = false, tintAll = false;
static float warmth = 0.0f, brightness = 1.0f;

static ImVec4 rgb(int r, int g, int b, int a = 255)
{
    return ImVec4(r / 255.f, g / 255.f, b / 255.f, a / 255.f);
}
static const ImVec4 ACCENT = rgb(235, 80, 30);

static void apply_theme()
{
    ImGuiStyle st;
    if (dark) ImGui::StyleColorsDark(&st); else ImGui::StyleColorsLight(&st);
    st.WindowRounding = 0;
    st.FrameRounding = 6;
    st.PopupRounding = 12;
    st.GrabRounding = 12;
    st.WindowBorderSize = 0;
    st.ScaleAllSizes(S);
    st.FontSizeBase = 17.0f;
    st.FontScaleDpi = S;
    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg] = dark ? rgb(30, 30, 34) : rgb(247, 244, 241);
    c[ImGuiCol_PopupBg] = dark ? rgb(44, 44, 50) : rgb(255, 255, 255);
    c[ImGuiCol_Text] = dark ? rgb(232, 232, 232) : rgb(35, 35, 40);
    c[ImGuiCol_FrameBg] = dark ? rgb(58, 58, 64) : rgb(234, 228, 224);
    c[ImGuiCol_Button] = rgb(0, 0, 0, 0);
    c[ImGuiCol_ButtonHovered] = rgb(235, 80, 30, 50);
    c[ImGuiCol_ButtonActive] = rgb(235, 80, 30, 90);
    c[ImGuiCol_Header] = rgb(235, 80, 30, 45);
    c[ImGuiCol_HeaderHovered] = rgb(235, 80, 30, 65);
    c[ImGuiCol_CheckMark] = c[ImGuiCol_SliderGrab] = c[ImGuiCol_SliderGrabActive] = ACCENT;
    ImGui::GetStyle() = st;
}

// Icons are drawn with lines, so no icon font or image files are needed
enum Icon { SEARCH_NONE, SIDEBAR, OPEN, MOON, EYE, DOTS, GEAR, GRID, LIST, FIT, PLUS, MINUS };

static void draw_icon(ImDrawList* d, Icon icon, ImVec2 c, ImU32 col, ImU32 bg)
{
    float u = 9.0f * S, t = 1.8f * S;
    auto P = [&](float x, float y) { return ImVec2(c.x + x * u, c.y + y * u); };
    switch (icon) {
    case SIDEBAR:
        d->AddRect(P(-1, -1), P(1, 1), col, 3 * S, 0, t);
        d->AddLine(P(-0.3f, -1), P(-0.3f, 1), col, t);
        break;
    case OPEN:
        d->AddRect(P(-0.8f, -1), P(0.8f, 1), col, 2 * S, 0, t);
        d->AddLine(P(-0.4f, 0), P(0.4f, 0), col, t);
        d->AddLine(P(0, -0.4f), P(0, 0.4f), col, t);
        break;
    case MOON:
        d->AddCircleFilled(c, u, col);
        d->AddCircleFilled(P(0.45f, -0.4f), u * 0.85f, bg);
        break;
    case EYE:
        d->AddBezierCubic(P(-1.1f, 0), P(-0.4f, -0.9f), P(0.4f, -0.9f), P(1.1f, 0), col, t);
        d->AddBezierCubic(P(-1.1f, 0), P(-0.4f, 0.9f), P(0.4f, 0.9f), P(1.1f, 0), col, t);
        d->AddCircle(c, u * 0.3f, col, 0, t);
        break;
    case DOTS:
        for (int i = -1; i <= 1; i++) d->AddCircleFilled(P(0, i * 0.7f), 2 * S, col);
        break;
    case GEAR:
        d->AddCircle(c, u * 0.65f, col, 0, t);
        d->AddCircle(c, u * 0.2f, col, 0, t);
        for (int i = 0; i < 8; i++) {
            float a = i * 0.7854f;
            d->AddLine(P(0.65f * cosf(a), 0.65f * sinf(a)), P(cosf(a), sinf(a)), col, t * 1.5f);
        }
        break;
    case GRID:
        for (int x = 0; x < 2; x++) for (int y = 0; y < 2; y++)
            d->AddRect(P(-0.9f + x, -0.9f + y), P(-0.1f + x, -0.1f + y), col, 2 * S, 0, t);
        break;
    case LIST:
        d->AddLine(P(-0.9f, -0.6f), P(0.9f, -0.6f), col, t);
        d->AddLine(P(-0.9f, 0), P(0.4f, 0), col, t);
        d->AddLine(P(-0.9f, 0.6f), P(0.7f, 0.6f), col, t);
        break;
    case FIT:
        for (int x = -1; x <= 1; x += 2) for (int y = -1; y <= 1; y += 2) {
            d->AddLine(P((float)x, (float)y), P(x * 0.4f, (float)y), col, t);
            d->AddLine(P((float)x, (float)y), P((float)x, y * 0.4f), col, t);
        }
        break;
    case PLUS:
        d->AddLine(P(0, -0.8f), P(0, 0.8f), col, t);
    // fall through
    case MINUS:
        d->AddLine(P(-0.8f, 0), P(0.8f, 0), col, t);
        break;
    default: break;
    }
}

static bool icon_button(const char* id, Icon icon, const char* tip, bool active = false)
{
    ImVec2 size(38 * S, 38 * S), pos = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton(id, size);
    bool hover = ImGui::IsItemHovered();
    ImDrawList* d = ImGui::GetWindowDrawList();
    ImVec4 bgv = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
    if (active || hover) {
        bgv = dark ? rgb(75, 50, 44) : rgb(253, 225, 212);
        d->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), ImGui::GetColorU32(bgv), 8 * S);
    }
    ImU32 col = ImGui::GetColorU32(active ? ACCENT : ImGui::GetStyleColorVec4(ImGuiCol_Text));
    draw_icon(d, icon, ImVec2(pos.x + size.x / 2, pos.y + size.y / 2), col, ImGui::GetColorU32(bgv));
    if (hover) ImGui::SetTooltip("%s", tip);
    return clicked;
}

static bool round_button(const char* id, Icon icon, const char* tip)
{
    float side = 48 * S;
    ImVec2 pos = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton(id, ImVec2(side, side));
    ImDrawList* d = ImGui::GetWindowDrawList();
    ImVec2 c(pos.x + side / 2, pos.y + side / 2);
    ImU32 bg = ImGui::GetColorU32(ImGui::IsItemHovered() ? rgb(60, 58, 100) : rgb(30, 27, 68));
    d->AddCircleFilled(c, side / 2, bg);
    draw_icon(d, icon, c, IM_COL32_WHITE, bg);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
    return clicked;
}

static void set_zoom(float z)
{
    zoom = std::max(0.25f, std::min(z, 4.0f));
    zoomChanged = ImGui::GetTime();
    jumpTo = current;
}

static void go_to(int p)
{
    if (!sizes.empty()) jumpTo = std::max(0, std::min(p, (int)sizes.size() - 1));
}

static void preset(float w, float b) { warmth = w; brightness = b; filterOn = w > 0 || b < 1; }

static void filter_popup()
{
    if (!ImGui::BeginPopup("filter")) return;
    ImGui::TextUnformatted("Blue Light Filter");
    ImGui::SameLine(260 * S);
    ImGui::Checkbox("##on", &filterOn);
    ImGui::Separator();
    struct { const char* n; float w, b; } p[] = {
        { "Off", 0, 1 }, { "Soft", .25f, 1 }, { "Reading", .40f, .95f },
        { "Amber", .65f, .92f }, { "Night", .85f, .75f } };
    for (int i = 0; i < 5; i++) {
        if (i) ImGui::SameLine();
        if (ImGui::Button(p[i].n)) preset(p[i].w, p[i].b);
    }
    float w = warmth * 100, b = brightness * 100;
    ImGui::TextUnformatted("Warmth");
    ImGui::SetNextItemWidth(300 * S);
    if (ImGui::SliderFloat("##warm", &w, 0, 100, "%.0f%%")) { warmth = w / 100; filterOn = true; }
    ImGui::TextUnformatted("Brightness");
    ImGui::SetNextItemWidth(300 * S);
    if (ImGui::SliderFloat("##bright", &b, 40, 100, "%.0f%%")) { brightness = b / 100; filterOn = true; }
    ImGui::Separator();
    ImGui::Checkbox("Tint entire window", &tintAll);
    ImGui::SameLine(250 * S);
    if (ImGui::Button("Reset")) { preset(0, 1); tintAll = false; }
    ImGui::EndPopup();
}

static void apply_filter(ImDrawList* d, ImVec2 a, ImVec2 b)
{
    if (!filterOn) return;
    ImU32 col = ImGui::ColorConvertFloat4ToU32(ImVec4(
        brightness, brightness * (1 - 0.25f * warmth), brightness * (1 - 0.65f * warmth), 1));
    d->AddCallback(multiply_callback, nullptr);
    d->AddRectFilled(a, b, col);
    d->AddCallback(ImGui::GetPlatformIO().DrawCallback_ResetRenderState, nullptr);
}

static const ImGuiWindowFlags PANEL = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;

static void toolbar(HWND hwnd, float width, float h)
{
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(width, h));
    ImGui::Begin("toolbar", nullptr, PANEL | ImGuiWindowFlags_NoScrollWithMouse);
    ImVec2 tl(12 * S, 11 * S);
    ImGui::SetCursorPos(tl);
    if (icon_button("side", SIDEBAR, "Sidebar (F9)", showSidebar)) showSidebar = !showSidebar;
    ImGui::SameLine();
    if (icon_button("open", OPEN, "Open (Ctrl+O)")) g_pendingFile = ask_file(hwnd);

    float tw = ImGui::CalcTextSize(fileName.c_str()).x;
    float tx = std::max(110 * S, (width - tw) / 2);
    ImGui::PushClipRect(ImVec2(110 * S, 0), ImVec2(width - 350 * S, h), true);
    ImGui::SetCursorPos(ImVec2(tx, 20 * S));
    ImGui::TextUnformatted(fileName.c_str());
    ImGui::PopClipRect();

    ImGui::SetCursorPos(ImVec2(width - 340 * S, 16 * S));
    int page = current + 1;
    ImGui::SetNextItemWidth(62 * S);
    if (ImGui::InputInt("##page", &page, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue)) go_to(page - 1);
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::Text("of %d", (int)sizes.size());

    ImGui::SetCursorPos(ImVec2(width - 180 * S, 11 * S));
    if (icon_button("moon", MOON, "Dark mode (Ctrl+D)", dark)) { dark = !dark; apply_theme(); }
    ImGui::SameLine();
    if (icon_button("eye", EYE, "Blue light filter (Ctrl+B)", filterOn)) ImGui::OpenPopup("filter");
    ImGui::SetNextWindowPos(ImVec2(width - 12 * S, h), ImGuiCond_Appearing, ImVec2(1, 0));
    filter_popup();
    ImGui::SameLine();
    if (icon_button("more", DOTS, "More")) ImGui::OpenPopup("more");
    if (ImGui::BeginPopup("more")) {
        if (ImGui::MenuItem("First page", "Home")) go_to(0);
        if (ImGui::MenuItem("Last page", "End")) go_to((int)sizes.size() - 1);
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (icon_button("gear", GEAR, "Settings")) ImGui::OpenPopup("settings");
    if (ImGui::BeginPopup("settings")) {
        if (ImGui::Checkbox("Dark mode", &dark)) apply_theme();
        ImGui::Checkbox("Show sidebar", &showSidebar);
        ImGui::Checkbox("Fit to width", &fitWidth);
        ImGui::EndPopup();
    }
    ImGui::GetWindowDrawList()->AddRectFilledMultiColor(ImVec2(0, h - 3 * S), ImVec2(width, h),
        IM_COL32(245, 20, 30, 255), IM_COL32(255, 140, 0, 255),
        IM_COL32(255, 140, 0, 255), IM_COL32(245, 20, 30, 255));
    ImGui::End();
}

// Returns true if another thumbnail still has to be rendered
static bool sidebar(float top, float width, float height)
{
    bool more = false, rendered = false;
    ImGui::SetNextWindowPos(ImVec2(0, top));
    ImGui::SetNextWindowSize(ImVec2(width, height));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, dark ? rgb(38, 36, 40) : rgb(243, 236, 232));
    ImGui::Begin("sidebar", nullptr, PANEL);
    ImGui::BeginChild("list", ImVec2(0, -48 * S));
    if (tab == 0) {
        static int lastCurrent = -1;
        float cell = 300 * S, y0 = ImGui::GetScrollY(), view = ImGui::GetWindowHeight();
        if (current != lastCurrent) {        // keep the current thumbnail visible
            if (current * cell < y0 || (current + 1) * cell > y0 + view)
                ImGui::SetScrollY(current * cell);
            lastCurrent = current;
        }
        int n = (int)sizes.size();
        int first = std::max(0, (int)(y0 / cell)), last = std::min(n - 1, (int)((y0 + view) / cell));
        evict(thumbs, first, last);
        for (int i = first; i <= last; i++) {
            float k = std::min(208 * S / sizes[i].x, 260 * S / sizes[i].y);
            ImVec2 sz(sizes[i].x * k, sizes[i].y * k);
            ImGui::SetCursorPos(ImVec2(8 * S, i * cell));
            ImGui::PushID(i);
            if (ImGui::Selectable("##t", i == current, 0, ImVec2(0, cell - 8 * S))) go_to(i);
            ImGui::PopID();
            float x = (ImGui::GetWindowWidth() - sz.x) / 2;
            ImGui::SetCursorPos(ImVec2(x, i * cell + 10 * S));
            auto it = thumbs.find(i);
            if (it == thumbs.end() && !rendered) {
                thumbs[i] = { render_page(i, k), k };
                it = thumbs.find(i);
                rendered = true;
            }
            if (it != thumbs.end() && it->second.view)
                ImGui::Image((ImTextureID)(intptr_t)it->second.view, sz);
            else {
                ImGui::Dummy(sz);
                if (it == thumbs.end()) more = true;
            }
            char num[16];
            snprintf(num, sizeof num, "%d", i + 1);
            ImGui::SetCursorPos(ImVec2((ImGui::GetWindowWidth() - ImGui::CalcTextSize(num).x) / 2,
                i * cell + 272 * S));
            ImGui::TextUnformatted(num);
        }
        ImGui::SetCursorPos(ImVec2(0, n * cell));
        ImGui::Dummy(ImVec2(1, 1));
    } else {
        evict(thumbs, 1, 0);
        if (outline.empty()) ImGui::TextUnformatted("No table of contents");
        for (size_t i = 0; i < outline.size(); i++) {
            ImGui::PushID((int)i);
            float ind = outline[i].depth * 14 * S + 1;
            ImGui::Indent(ind);
            if (ImGui::Selectable(outline[i].title.c_str()) && outline[i].page >= 0)
                go_to(outline[i].page);
            ImGui::Unindent(ind);
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    if (icon_button("grid", GRID, "Thumbnails", tab == 0)) tab = 0;
    ImGui::SameLine(0, 24 * S);
    if (icon_button("toc", LIST, "Contents", tab == 1)) tab = 1;
    ImGui::End();
    ImGui::PopStyleColor();
    return more;
}

static void dashed_line(ImDrawList* d, ImVec2 a, ImVec2 b, ImU32 col)
{
    float len = sqrtf((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
    if (len < 1) return;
    ImVec2 dir((b.x - a.x) / len, (b.y - a.y) / len);
    for (float t = 0; t < len; t += 12 * S) {
        float e = std::min(t + 8 * S, len);
        d->AddLine(ImVec2(a.x + dir.x * t, a.y + dir.y * t),
                   ImVec2(a.x + dir.x * e, a.y + dir.y * e), col, 2 * S);
    }
}

// Shown when no PDF is open: logo, open button, drop zone
static void empty_state(ImVec2 size)
{
    float logo = std::min(size.y * 0.32f, 260 * S);
    float btnW = 240 * S, btnH = 46 * S;
    float dropW = 360 * S, dropH = 180 * S;
    float gap = 22 * S;
    float total = logo + gap + btnH + gap + dropH;
    float y = std::max(20 * S, (size.y - total) / 2);

    ImGui::SetCursorPos(ImVec2((size.x - logo) / 2, y));
    ImGui::Image((ImTextureID)(intptr_t)g_logo, ImVec2(logo, logo));
    y += logo + gap;

    ImGui::SetCursorPos(ImVec2((size.x - btnW) / 2, y));
    ImGui::PushStyleColor(ImGuiCol_Button, ACCENT);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, rgb(255, 100, 50));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, rgb(200, 60, 20));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    if (ImGui::Button("Open a PDF", ImVec2(btnW, btnH))) g_pendingFile = ask_file(g_hwnd);
    ImGui::PopStyleColor(4);
    y += btnH + gap;

    ImGui::SetCursorPos(ImVec2((size.x - dropW) / 2, y));
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* d = ImGui::GetWindowDrawList();
    ImU32 border = ImGui::GetColorU32(rgb(220, 150, 130));
    ImVec2 q(p.x + dropW, p.y + dropH);
    dashed_line(d, p, ImVec2(q.x, p.y), border);
    dashed_line(d, ImVec2(q.x, p.y), q, border);
    dashed_line(d, q, ImVec2(p.x, q.y), border);
    dashed_line(d, ImVec2(p.x, q.y), p, border);

    const char* hint = "Drag a PDF here";
    ImVec2 t = ImGui::CalcTextSize(hint);
    ImGui::SetCursorPos(ImVec2((size.x - t.x) / 2, y + (dropH - t.y) / 2));
    ImGui::TextUnformatted(hint);
}

// Returns true if another page still has to be rendered
static bool viewer(ImVec2 pos, ImVec2 size)
{
    bool more = false;
    ImGui::SetNextWindowPos(pos);
    ImGui::SetNextWindowSize(size);
    ImGui::Begin("viewer", nullptr, PANEL | ImGuiWindowFlags_HorizontalScrollbar);
    // NoDecoration hides scrollbars, so the page area gets its own scrolling child
    ImGui::SetCursorPos(ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("pages", size, 0, ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PopStyleVar();

    if (!doc) {
        empty_state(size);
    } else {
        int n = (int)sizes.size();
        float gap = 12 * S;
        if (fitWidth) {
            float z = std::max(0.25f, std::min((size.x - 80 * S) / sizes[current].x, 3.0f));
            if (fabsf(z - zoom) > 0.01f) set_zoom(z);
        }
        std::vector<float> top(n + 1, 0);
        float widest = 0;
        for (int i = 0; i < n; i++) {
            top[i + 1] = top[i] + sizes[i].y * zoom + gap;
            widest = std::max(widest, sizes[i].x * zoom);
        }
        float scroll = ImGui::GetScrollY();
        bool jumping = jumpTo >= 0;
        if (jumping) {
            scroll = top[jumpTo];
            ImGui::SetScrollY(scroll);
        }
        int first = (int)(std::upper_bound(top.begin(), top.end(), scroll) - top.begin()) - 1;
        first = std::max(0, std::min(first, n - 1));
        int last = first;
        while (last + 1 < n && top[last + 1] < scroll + size.y) last++;
        int mid = first;
        while (mid < last && top[mid + 1] < scroll + size.y / 3) mid++;
        current = jumping ? jumpTo : mid;
        jumpTo = -1;

        int extra = zoom > 2.0f ? 0 : 1;   // no look-ahead at high zoom
        int lo = std::max(0, first - extra), hi = std::min(n - 1, last + extra);
        evict(pages, lo, hi);

        // Render at most one page per frame so the window stays responsive
        bool settled = ImGui::GetTime() - zoomChanged > 0.2;
        bool rendered = false;
        for (int k = 0; k <= hi - lo; k++) {
            int i = first + k <= hi ? first + k : lo + (first + k - hi - 1);
            Tex& t = pages[i];
            if (!t.view || (settled && fabsf(t.zoom - zoom) > 0.001f)) {
                if (rendered) { more = true; break; }
                if (t.view) t.view->Release();
                t = { render_page(i, zoom), zoom };
                rendered = true;
            } else if (fabsf(t.zoom - zoom) > 0.001f) more = true;
        }

        float area = std::max(size.x, widest + 40 * S);
        for (int i = first; i <= last; i++) {
            ImVec2 sz(sizes[i].x * zoom, sizes[i].y * zoom);
            ImGui::SetCursorPos(ImVec2((area - sz.x) / 2, top[i]));
            auto it = pages.find(i);
            if (it != pages.end() && it->second.view)
                ImGui::Image((ImTextureID)(intptr_t)it->second.view, sz);
            else
                ImGui::Dummy(sz);
        }
        ImGui::SetCursorPos(ImVec2(area - 1, top[n]));
        ImGui::Dummy(ImVec2(1, 1));
    }
    if (filterOn && !tintAll) {
        ImVec2 a = ImGui::GetWindowPos();
        apply_filter(ImGui::GetWindowDrawList(), a, ImVec2(a.x + size.x, a.y + size.y));
    }
    ImGui::EndChild();
    ImGui::End();

    // Floating buttons
    ImGui::SetNextWindowPos(ImVec2(pos.x + size.x - 28 * S, pos.y + size.y - 20 * S),
        ImGuiCond_Always, ImVec2(1, 1));
    ImGui::Begin("floating", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
    if (round_button("fit", FIT, "Fit to width")) fitWidth = true;
    if (round_button("in", PLUS, "Zoom in (Ctrl +)")) { fitWidth = false; set_zoom(zoom * 1.2f); }
    if (round_button("out", MINUS, "Zoom out (Ctrl -)")) { fitWidth = false; set_zoom(zoom / 1.2f); }
    ImGui::End();
    return more;
}

static void shortcuts(HWND hwnd)
{
    ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput) return;
    if (io.KeyCtrl) {
        if (ImGui::IsKeyPressed(ImGuiKey_O, false)) g_pendingFile = ask_file(hwnd);
        if (ImGui::IsKeyPressed(ImGuiKey_D, false)) { dark = !dark; apply_theme(); }
        if (ImGui::IsKeyPressed(ImGuiKey_B, false)) {
            filterOn = !filterOn;
            if (filterOn && warmth == 0 && brightness == 1) preset(.40f, .95f);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Equal)) { fitWidth = false; set_zoom(zoom * 1.2f); }
        if (ImGui::IsKeyPressed(ImGuiKey_Minus)) { fitWidth = false; set_zoom(zoom / 1.2f); }
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F9, false)) showSidebar = !showSidebar;
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) go_to(current + 1);
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) go_to(current - 1);
    if (ImGui::IsKeyPressed(ImGuiKey_Home)) go_to(0);
    if (ImGui::IsKeyPressed(ImGuiKey_End)) go_to((int)sizes.size() - 1);
}

static LRESULT WINAPI wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (ImGui_ImplWin32_WndProcHandler(h, msg, wp, lp)) return 1;
    switch (msg) {
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) { g_resizeW = LOWORD(lp); g_resizeH = HIWORD(lp); }
        return 0;
    case WM_DROPFILES: {
        wchar_t buf[2048];
        if (DragQueryFileW((HDROP)wp, 0, buf, 2048)) g_pendingFile = buf;
        DragFinish((HDROP)wp);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    ImGui_ImplWin32_EnableDpiAwareness();
    WNDCLASSEXW wc = { sizeof wc, CS_CLASSDC, wnd_proc, 0, 0, inst };
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = L"LiteReader";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"LiteReader", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 1280, 800, nullptr, nullptr, inst, nullptr);
    g_hwnd = hwnd;
    if (!init_d3d(hwnd)) return 1;
    create_logo();

    ctx = fz_new_context(nullptr, nullptr, 32 << 20);
    if (!ctx) return 1;
    fz_try(ctx) fz_register_document_handlers(ctx);
    fz_catch(ctx) return 1;

    ShowWindow(hwnd, SW_SHOWMAXIMIZED);
    DragAcceptFiles(hwnd, TRUE);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    if (GetFileAttributesA("C:\\Windows\\Fonts\\segoeui.ttf") != INVALID_FILE_ATTRIBUTES)
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf");
    S = ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd);
    apply_theme();
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_dev, g_dc);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1) g_pendingFile = argv[1];
    LocalFree(argv);

    int busy = 3;   // frames still to draw before going to sleep
    bool running = true;
    while (running) {
        // Sleep while nothing happens: saves CPU and battery
        if (busy <= 0) MsgWaitForMultipleObjects(0, nullptr, FALSE, 500, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            busy = 10;
            if (msg.message == WM_QUIT) running = false;
        }
        if (!running) break;
        if (IsIconic(hwnd)) { busy = 0; continue; }
        if (g_resizeW) {
            if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
            g_swap->ResizeBuffers(0, g_resizeW, g_resizeH, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeW = g_resizeH = 0;
            create_target();
            busy = 3;
        }
        if (!g_pendingFile.empty()) {
            std::wstring f;
            f.swap(g_pendingFile);
            if (open_document(hwnd, f)) { current = 0; jumpTo = 0; fitWidth = true; }
            busy = 10;
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        shortcuts(hwnd);

        ImVec2 ds = io.DisplaySize;
        float bar = 62 * S, side = showSidebar ? 300 * S : 0;
        bool more = false;
        toolbar(hwnd, ds.x, bar);
        if (showSidebar) more |= sidebar(bar, side, ds.y - bar);
        else evict(thumbs, 1, 0);
        more |= viewer(ImVec2(side, bar), ImVec2(ds.x - side, ds.y - bar));
        if (tintAll) apply_filter(ImGui::GetForegroundDrawList(), ImVec2(0, 0), ds);

        ImGui::Render();
        ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
        g_dc->OMSetRenderTargets(1, &g_rtv, nullptr);
        g_dc->ClearRenderTargetView(g_rtv, &bg.x);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swap->Present(1, 0);
        busy = more ? 3 : busy - 1;
    }

    release(pages);
    release(thumbs);
    if (g_logo) g_logo->Release();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    fz_drop_document(ctx, doc);
    fz_drop_context(ctx);
    if (g_multiply) g_multiply->Release();
    if (g_rtv) g_rtv->Release();
    g_swap->Release();
    g_dc->Release();
    g_dev->Release();
    return 0;
}
