// the parts of the F10 panel's Dashboard: the profiles and what links players (xam/link.h)
#include "app/server_page.h"

#include <string>

#include "app/app.h"
#include "app/panel.h"
#include "xam/link.h"
#include "xam/system_ui.h"

namespace app::panel {

namespace link = xam::link;

namespace {

void GreyRow(const char* text) {
    ImGui::BeginDisabled();
    ButtonRow(text);
    ImGui::EndDisabled();
}

void PlayerRow(const link::Player& player) {
    RowBox box = MeasureRow();
    RowTexts(box, player.name.c_str(), (std::to_string(player.ping) + " MS").c_str());
    EndRow(box);
}

}  // namespace

void DrawProfiles() {
    Section("PROFILES");
    std::string chosen = xam::ChosenProfile();
    ImGui::PushID("profiles");  // one may be named as another row
    for (const std::string& name : xam::Profiles()) {
        std::string state = name == chosen ? Translate("SIGNED IN") : "";
        if (NameRow(name.c_str(), state.c_str(), name.c_str())) xam::SignIn(name);
    }
    ImGui::PopID();
    if (ButtonRow("CREATE PROFILE")) ShowSignIn();
}

void DrawServer() {
    Settings& s = Get();
    bool on = link::On();
    bool strong = link::HardToGuess(s.server_password);
    Section("ONLINE");
    ImGui::BeginDisabled(on);
    TextRow("PASSWORD", s.server_password, true);
    ImGui::EndDisabled();
    if (TextRow("FRIEND'S IP", s.join_ip) && on) link::AddFriend();
    ImGui::BeginDisabled(!on && !strong);
    if (ButtonRow(on ? "DISCONNECT" : "CONNECT", "connect")) {
        if (on)
            link::Disconnect();
        else
            link::Connect(s.server_password);
    }
    ImGui::EndDisabled();
    Section("PLAYERS");
    std::vector<link::Player> players = link::Players();
    for (const link::Player& player : players) PlayerRow(player);
    if (players.empty()) GreyRow(on ? "LOOKING FOR PLAYERS" : "NOT CONNECTED");
    SetHint(strong ? "Type the same password, and each other's IP over the internet"
                   : "The password needs 8 letters or more, a capital and a symbol");
}

void DrawDashboard() {
    DrawProfiles();
    DrawServer();
    ImGui::Dummy(ImVec2(0, ImGui::GetFontSize() * 0.5f));
    ImGui::Separator();
    if (ButtonRow("ACHIEVEMENTS")) ShowAchievements();
}

}  // namespace app::panel
