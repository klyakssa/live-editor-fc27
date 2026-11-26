// Окно оверлея: шрифты, тема (тёмная с зелёным акцентом), вкладки и подвал.
#include "overlay.h"
#include "../core/skillpoints.h"

#include "imgui.h"

#include <string>

namespace fc::overlay {
namespace {

std::atomic<bool> g_visible{false};
bool g_fullscreen = true;               // по умолчанию меню на весь экран; кнопка в подвале переключает

ImVec4 Rgb(int r, int g, int b, float a = 1.0f) { return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a); }

void SetupStyle()
{
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 8.0f;
    s.ChildRounding = 6.0f;
    s.FrameRounding = 5.0f;
    s.PopupRounding = 6.0f;
    s.GrabRounding = 4.0f;
    s.TabRounding = 5.0f;
    s.ScrollbarRounding = 6.0f;
    s.WindowPadding = ImVec2(12, 10);
    s.FramePadding = ImVec2(8, 5);
    s.ItemSpacing = ImVec2(8, 7);
    s.WindowBorderSize = 1.0f;
    s.FrameBorderSize = 1.0f;

    // Палитра: фон 16,23,34; панель 24,34,49; текст 230,236,244; акцент 102,227,172.
    const ImVec4 bg = Rgb(16, 23, 34, 0.96f), panel = Rgb(24, 34, 49), field = Rgb(25, 35, 49);
    const ImVec4 border = Rgb(57, 72, 91), hover = Rgb(36, 50, 68), ink = Rgb(230, 236, 244), muted = Rgb(140, 154, 173);
    const ImVec4 accent = Rgb(102, 227, 172), accentDim = Rgb(46, 120, 92), accentMid = Rgb(70, 170, 128);
    ImVec4* c = s.Colors;
    c[ImGuiCol_Text] = ink;
    c[ImGuiCol_TextDisabled] = muted;
    c[ImGuiCol_WindowBg] = bg;
    c[ImGuiCol_ChildBg] = Rgb(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = panel;
    c[ImGuiCol_Border] = border;
    c[ImGuiCol_FrameBg] = field;
    c[ImGuiCol_FrameBgHovered] = hover;
    c[ImGuiCol_FrameBgActive] = Rgb(44, 62, 84);
    c[ImGuiCol_TitleBg] = panel;
    c[ImGuiCol_TitleBgActive] = panel;
    c[ImGuiCol_TitleBgCollapsed] = panel;
    c[ImGuiCol_MenuBarBg] = panel;
    c[ImGuiCol_ScrollbarBg] = Rgb(16, 23, 34, 0.5f);
    c[ImGuiCol_CheckMark] = accent;
    c[ImGuiCol_SliderGrab] = accentMid;
    c[ImGuiCol_SliderGrabActive] = accent;
    c[ImGuiCol_Button] = Rgb(33, 44, 59);
    c[ImGuiCol_ButtonHovered] = accentDim;
    c[ImGuiCol_ButtonActive] = accentMid;
    c[ImGuiCol_Header] = accentDim;
    c[ImGuiCol_HeaderHovered] = Rgb(56, 140, 106);
    c[ImGuiCol_HeaderActive] = accentMid;
    c[ImGuiCol_Separator] = border;
    c[ImGuiCol_SeparatorHovered] = accentMid;
    c[ImGuiCol_SeparatorActive] = accent;
    c[ImGuiCol_ResizeGrip] = Rgb(102, 227, 172, 0.20f);
    c[ImGuiCol_ResizeGripHovered] = Rgb(102, 227, 172, 0.60f);
    c[ImGuiCol_ResizeGripActive] = accent;
    c[ImGuiCol_Tab] = panel;
    c[ImGuiCol_TabHovered] = accentDim;
    c[ImGuiCol_TabSelected] = Rgb(40, 96, 76);
    c[ImGuiCol_TabSelectedOverline] = accent;
    c[ImGuiCol_TabDimmed] = panel;
    c[ImGuiCol_TabDimmedSelected] = Rgb(34, 70, 58);
    c[ImGuiCol_TableHeaderBg] = panel;
    c[ImGuiCol_TableBorderStrong] = border;
    c[ImGuiCol_TableBorderLight] = Rgb(40, 52, 68);
    c[ImGuiCol_TableRowBgAlt] = Rgb(255, 255, 255, 0.03f);
    c[ImGuiCol_TextSelectedBg] = Rgb(102, 227, 172, 0.30f);
    c[ImGuiCol_NavCursor] = accent;
    c[ImGuiCol_PlotHistogram] = accentMid;
    c[ImGuiCol_PlotLines] = accent;
}

const std::string& VersionLine()
{
    static const std::string line = "FC27.exe " + sp::GameVersion();
    return line;
}

} // namespace

bool UiVisible() { return g_visible.load(); }
void UiToggle() { g_visible = !g_visible.load(); }

void UiSetupFonts()
{
    // Латиница + кириллица + типографские знаки (—, «», …, №) и стрелки.
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x0400, 0x052F, 0x2010, 0x2027, 0x2030, 0x203A,
                                     0x2116, 0x2116, 0x2190, 0x2199, 0x2212, 0x2212, 0};
    ImGuiIO& io = ImGui::GetIO();
    ImFont* font = nullptr;
    wchar_t windir[MAX_PATH] = {};
    UINT n = GetWindowsDirectoryW(windir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        const std::wstring path = std::wstring(windir) + L"\\Fonts\\segoeui.ttf";
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
            font = io.Fonts->AddFontFromFileTTF(Narrow(path).c_str(), 18.0f, nullptr, ranges);
    }
    if (!font) {
        Log("Шрифт segoeui.ttf не загружен — используется встроенный шрифт ImGui (без кириллицы)");
        io.Fonts->AddFontDefault();
    }
    SetupStyle();
}

void UiRender()
{
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse;
    const bool fullscreen = g_fullscreen;
    if (fullscreen) {
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos, ImGuiCond_Always);
        ImGui::SetNextWindowSize(viewport->WorkSize, ImGuiCond_Always);
        flags |= ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    } else {
        ImGui::SetNextWindowPos(ImVec2(40, 40), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(560, 460), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSizeConstraints(ImVec2(360, 240), ImVec2(FLT_MAX, FLT_MAX));
    }
    bool open = true;
    const bool begun = ImGui::Begin("FC 27 Live Editor", &open, flags);
    if (fullscreen) ImGui::PopStyleVar();
    if (begun) {
        const ImGuiStyle& style = ImGui::GetStyle();
        const float footer = ImGui::GetTextLineHeight() + style.ItemSpacing.y * 2 + 1.0f;
        if (ImGui::BeginChild("content", ImVec2(0, -footer))) {
            if (ImGui::BeginTabBar("tabs")) {
                if (ImGui::BeginTabItem("Очки навыков")) {
                    SkillPointsPage();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Стили игры")) {
                    PlaystylesPage();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Тренер")) {
                    CoachPage();
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
        }
        ImGui::EndChild();

        ImGui::Separator();
        if (ImGui::SmallButton(fullscreen ? "Окном" : "Во весь экран")) g_fullscreen = !fullscreen;
        ImGui::SameLine();
        const char* hint = "Insert — показать/скрыть · End — выключить";
        const std::string& version = VersionLine();
        const float left = ImGui::GetCursorPosX();
        const float right = left + ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(version.c_str()).x;
        ImGui::TextDisabled("%s", hint);
        if (right > left + ImGui::CalcTextSize(hint).x + style.ItemSpacing.x * 2) {
            ImGui::SameLine(right);
            ImGui::TextDisabled("%s", version.c_str());
        } else if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", version.c_str());   // узкое окно: версия во всплывающей подсказке
        }
    }
    ImGui::End();
    if (!open && UiVisible()) UiToggle();   // крестик окна = скрыть меню
}

} // namespace fc::overlay
