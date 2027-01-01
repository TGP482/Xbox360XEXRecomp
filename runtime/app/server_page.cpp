// the part of the F10 panel that links players (xam/link.h)
#include "app/server_page.h"

#include <string>

#include "app/app.h"
#include "app/panel.h"
#include "xam/link.h"

namespace app::panel {

namespace link = xam::link;

namespace {

void GreyRow(const char* text) {
    ImGui::BeginDisabled();
    ButtonRow(text);
    ImGui::EndDisabled();
}

// a name is never translated, so it is drawn here
void PlayerRow(const link::Player& player) {
    RowBox box = MeasureRow();
    float inset = ImGui::GetStyle().ItemInnerSpacing.x;
    std::string ping = std::to_string(player.ping) + " MS";
    ImGui::SetCursorPos(ImVec2(box.row_x + inset, box.row_y));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(player.name.c_str());
    ImGui::SetCursorPos(ImVec2(box.row_x + box.row_w - inset - ImGui::CalcTextSize(ping.c_str()).x, box.row_y));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(ping.c_str());
    EndRow(box);
}

}  // namespace

void DrawServer() {
    Settings& s = Get();
    bool on = link::On();
    Section("SERVER");
    ImGui::BeginDisabled(on);
    TextRow("SERVER NAME", s.server_name);
    TextRow("PASSWORD", s.server_password, ImGuiInputTextFlags_Password);
    ImGui::EndDisabled();
    if (TextRow("FRIEND'S IP", s.join_ip) && on) link::AddFriend();
    ImGui::BeginDisabled(s.server_name.empty());
    if (ButtonRow(on ? "DISCONNECT" : "CONNECT", "connect")) {
        if (on)
            link::Disconnect();
        else
            link::Connect(s.server_name, s.server_password);
    }
    ImGui::EndDisabled();
    Section("PLAYERS");
    std::vector<link::Player> players = link::Players();
    for (const link::Player& player : players) PlayerRow(player);
    if (players.empty()) GreyRow(on ? "LOOKING FOR PLAYERS" : "NOT CONNECTED");
    SetHint("Type the same name and password, and each other's IP over the internet");
}

}  // namespace app::panel
