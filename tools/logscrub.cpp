// logscrub <in> <out> [game folder]: run the mod's log privacy filter over a log file (checks and old logs).
// The mod hides the game folder it runs from as <game>; this tool runs elsewhere, so give that folder (the one that
// holds Build\Final) to hide it in a log too.
#include <cstdio>
#include <fstream>
#include <string>
#include "../src/log.h"
int main(int argc, char** argv) {
    if (argc < 3) return 1;
    coop::LogSanitizeInit();
    coop::LogSanitizeShellFolders();
    if (argc > 3) {
        std::string game = argv[3];
        while (!game.empty() && (game.back() == '\\' || game.back() == '/')) game.pop_back();
        if (game.size() >= 3) coop::LogAddSecret(game.c_str(), "<game>");
    }
    std::ifstream in(argv[1], std::ios::binary);
    std::ofstream out(argv[2], std::ios::binary);
    std::string line;
    while (std::getline(in, line)) out << coop::SanitizeLogText(line) << "\n";
    return 0;
}
