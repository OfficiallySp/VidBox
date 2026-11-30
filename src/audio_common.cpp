// Parts of audio.h shared by every backend.
#include "audio.h"

#include <algorithm>
#include <cctype>

static std::vector<std::string> Words(const std::string& s) {
  std::vector<std::string> w;
  std::string cur;
  for (char c : s + " ") {
    if (std::isalnum(static_cast<unsigned char>(c))) cur += char(std::tolower(static_cast<unsigned char>(c)));
    else if (!cur.empty()) { w.push_back(cur); cur.clear(); }
  }
  return w;
}

int AudioPassthrough::MatchInput(const std::vector<AudioDevice>& inputs, const std::string& videoName) {
  static const char* generic[] = {"hdmi", "video", "audio", "usb", "capture", "device", "microphone", "line", "input",
                                  "digital", "interface", "the"};
  std::vector<std::string> vw = Words(videoName);
  bool videoHdmi = std::find(vw.begin(), vw.end(), "hdmi") != vw.end();
  int best = -1, bestScore = 0;
  for (int i = 0; i < int(inputs.size()); ++i) {
    std::vector<std::string> aw = Words(inputs[i].name);
    int score = 0;
    for (auto& w : vw) {
      if (w.size() < 3 || std::find(std::begin(generic), std::end(generic), w) != std::end(generic)) continue;
      if (std::find(aw.begin(), aw.end(), w) != aw.end()) score += 10;
    }
    bool audioHdmi = std::find(aw.begin(), aw.end(), "hdmi") != aw.end();
    if (score > 0 && audioHdmi) score += videoHdmi ? 5 : 3;  // HDMI audio over a line/mic input on the same card
    if (score == 0) {
      // Unrelated names: fall back to inputs that look like a capture card's.
      if (audioHdmi || std::find(aw.begin(), aw.end(), "capture") != aw.end()) score = 2;
    }
    if (score > bestScore) { bestScore = score; best = i; }
  }
  return best;
}
