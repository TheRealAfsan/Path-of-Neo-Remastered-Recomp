// UWP PORT: downloads the author's HD texture pack and HD films from their own release page into the app's folder, with
// progress. Nothing is hosted by the port. Rows in the settings overlay (features.cpp); src/common/hd_pack.cpp.
#pragma once
#include <string>

namespace hd_pack {
enum Pack : int { kTextures = 0, kMovies = 1, kPacks = 2 };

void Init();                 // looks at what is there already
void Press(int pack);        // starts, pauses or goes on
bool Installed(int pack);
bool Busy(int pack);         // waiting or downloading
float Progress(int pack);    // 0..1, below 0: no bar
std::string Status(int pack);  // the row's short value
std::string Help(int pack);    // the line under the rows
// a short line for outside the menu ("" none) and its bar (below 0 none)
std::string Notice(float& bar);
void MenuClosed();
// where the packs are, and moving them to a USB drive and back
void MovePress();
float MoveProgress();
std::string MoveStatus();
std::string MoveHelp();
}  // namespace hd_pack
