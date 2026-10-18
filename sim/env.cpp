#include "env.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace ws_sim {

bool SnakeEnv::save(const std::string &path, std::string *err) const {
  std::ofstream out(path);
  if (!out) {
    if (err != nullptr)
      *err = "cannot open " + path + " for writing";
    return false;
  }
  out << "# snake-sim env v1\n";
  out << "w " << w << "\nh " << h << "\n";
  out << "meta " << (meta.empty() ? "-" : meta) << "\n";
  out << "bg\n";
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++)
      out << (x != 0 ? " " : "") << std::hex << bg[(size_t) y * w + x];
    out << "\n";
  }
  out << std::dec;
  if (body.empty()) {
    out << "body -\n";
  } else {
    out << "body";
    for (uint16_t idx : body)
      out << " " << idx;
    out << "\n";
  }
  if (food == 0xFFFF)
    out << "food -\n";
  else
    out << "food " << food << "\n";
  return out.good();
}

bool SnakeEnv::load(const std::string &path, std::string *err) {
  std::ifstream in(path);
  if (!in) {
    if (err != nullptr)
      *err = "cannot open " + path;
    return false;
  }
  auto seterr = [&](const std::string &what) {
    if (err != nullptr)
      *err = path + ": " + what;
  };

  std::string line;
  bool have_header = false, bg_started = false, bg_done = false;
  size_t bg_rows = 0;
  body.clear();
  food = 0xFFFF;
  dead = false;
  meta.clear();

  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.empty() || line[0] == '#')
      continue;
    std::istringstream ss(line);
    std::string key;
    ss >> key;
    if (!have_header) {
      if (key == "w" || key == "h") {
        int v;
        ss >> v;
        if (key == "w")
          w = v;
        else
          h = v;
        continue;
      }
      if (key == "meta") {
        std::string rest;
        std::getline(ss, rest);
        if (!rest.empty() && rest[0] == ' ')
          rest.erase(0, 1);
        meta = (rest == "-") ? "" : rest;
        dead = meta.find("dead=yes") != std::string::npos;
        have_header = true;
        continue;
      }
      seterr("expected w/h/meta header, got: " + line);
      return false;
    }
    if (!bg_started) {
      if (key == "bg") {
        bg_started = true;
        bg.assign((size_t) w * h, 0);
        continue;
      }
      seterr("expected 'bg', got: " + line);
      return false;
    }
    if (!bg_done) {
      // bg row: w hex words
      std::istringstream row(line);
      for (int x = 0; x < w; x++) {
        unsigned v;
        if (!(row >> std::hex >> v)) {
          seterr("bg row " + std::to_string(bg_rows) + ": expected " + std::to_string(w) + " hex words");
          return false;
        }
        bg[(size_t) bg_rows * w + x] = (uint16_t) v;
      }
      if (++bg_rows == (size_t) h)
        bg_done = true;
      continue;
    }
    if (key == "body") {
      std::string tok;
      ss >> tok;
      if (tok == "-")
        continue;
      do {
        body.push_back((uint16_t) std::stoi(tok));
      } while (ss >> tok);
    } else if (key == "food") {
      std::string tok;
      ss >> tok;
      if (tok != "-")
        food = (uint16_t) std::stoi(tok);
    } else if (key == "w" || key == "h" || key == "meta") {
      seterr("unexpected header line after bg: " + line);
      return false;
    } else {
      seterr("unknown line: " + line);
      return false;
    }
  }
  if (!bg_done) {
    seterr("truncated bg (" + std::to_string(bg_rows) + "/" + std::to_string(h) + " rows)");
    return false;
  }
  return true;
}

}  // namespace ws_sim
