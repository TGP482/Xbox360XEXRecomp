// The link between the players who typed the same password. Each one gets a made up address, which is
// all the title ever sees of them; what it sends there goes to that player's PC encrypted.
#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace xam::link {

// for a page to draw and press
bool HardToGuess(const std::string& password);  // long enough, with a capital and a symbol
void Connect(const std::string& password);      // only with one that is
void Disconnect();
void AddFriend();  // the friend's IP was typed while connected
void Resume();  // connects again when the title restarted itself while the link was on
void Close();   // for that restart
bool On();  // from Connect until Disconnect
struct Player {
    std::string name;
    int ping = 0;  // in ms
};
std::vector<Player> Players();  // the others, none when the link is off
std::set<std::string> Secrets();  // for a crash dump to leave out: the password, its key and the players' addresses

// the matches we host, in session.cpp's own bytes, kept up to date on every linked PC
void Share(const std::vector<uint8_t>& matches);
struct Host {
    uint32_t address;
    std::string name;
    std::vector<uint8_t> matches;
};
std::vector<Host> Matches();  // the others'
// leaderboards, in stats.cpp's own bytes, which always arrive. Every linked player gets our newest ones, and the one
// with this address the results of a match we hosted
void ShareStats(const std::vector<uint8_t>& stats);
void SendStats(uint32_t address, const std::vector<uint8_t>& results);
// asked over and over while the title finds no match to join: true once it is this player's turn to host one
bool OursToHost();

// for the title's sockets; addresses and ports in network order
bool MadeUp(uint32_t address);   // a player's, one that left too
bool Present(uint32_t address);  // linked now
uint32_t AddressOf(const uint8_t* xnaddr);  // the player's who has this XNADDR, 0 for none
bool XnAddrOf(uint32_t address, uint8_t* out);
int PingOf(uint32_t address);  // in ms, below 0 when not linked
// from and to are the title's ports, INADDR_BROADCAST goes to everyone
void Send(uint32_t address, uint16_t from, uint16_t to, const uint8_t* data, int len);

}  // namespace xam::link

// what the link and the sessions ask of net.cpp
namespace kernel {

constexpr uint32_t kXnAddrSize = 0x24;
void OwnXnAddr(uint8_t* out);
void Random(uint32_t va, uint32_t n);  // fills n bytes of guest memory
uint32_t JoinAddress();  // the join IP setting's, 0 for none
bool Private(uint32_t address);  // only reached on its own network
struct Card {
    uint32_t address;
    uint32_t mask;
};
std::vector<Card> Cards();  // this PC's network cards, a VPN's too
bool OnNetworkOf(const std::vector<Card>& cards, uint32_t address);
// a player's packet, from its made up address and port to the title's socket on port to
void ToTitle(uint32_t address, uint16_t from, uint16_t to, const uint8_t* data, int len);

}  // namespace kernel
