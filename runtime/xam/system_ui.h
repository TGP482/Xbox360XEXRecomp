#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace kernel {
struct Thread;
}

// what the console's own screens ask the player, for the host to draw
namespace xam {

constexpr int kNoButton = -1;  // backed out

struct Prompt {
    std::string title;  // the texts are UTF-8
    std::string text;
    std::vector<std::string> buttons;
    uint32_t focus = 0;  // the button picked first
    uint32_t result = 0;      // where the title wants the answer
    uint32_t overlapped = 0;
    std::shared_ptr<kernel::Thread> thread;  // the one that asked
};
void AnswerPrompt(const Prompt& box, int button);  // any thread

struct TextPrompt {
    std::string title;
    std::string text;       // what it's for
    std::wstring start;     // there before anything is typed
    size_t most = 0;        // letters the title has room for
    bool selected = false;  // start goes with the first letter typed
    bool ascii = false;     // a gamertag has no other letters
    uint32_t result = 0;
    uint32_t overlapped = 0;
    std::shared_ptr<kernel::Thread> thread;
};
void AnswerText(const TextPrompt& ask, const std::wstring* typed);  // any thread, null when backed out

constexpr size_t kMaxGamertag = 15;
std::string Gamertag();               // the signed in profile's name, "Player" until there is one
std::vector<std::string> Profiles();  // their names, oldest first
std::string ChosenProfile();          // the signed in one, or the one about to be
// any thread: signs in the profile of that name, made when there is none. One already in signs out first, which takes
// the title a second and sends most back to their first screen
void SignIn(const std::string& name);

}  // namespace xam
