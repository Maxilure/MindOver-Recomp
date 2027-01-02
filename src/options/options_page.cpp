// =============================================================================
// options/options_page.cpp -- see options_page.h
// =============================================================================
#include "options_page.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cctype>
#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>

#include "../data/data_patcher.h"
#include "../data/fight_tree.h"
#include "../data/pure3d.h"
#include "../ui/menu_pictures.h"
#include "../achievements/achievements.h"
#include "../players/players_setup.h"

namespace options_page {
namespace {

using pure3d::Bytes;
using pure3d::Node;

constexpr std::string_view kHostProject = "InGame.prj";
constexpr std::string_view kPageName = "InGame_Options_XENON.pag";
constexpr std::string_view kMenuName = "InGameOptionsMenu";
constexpr std::string_view kMapPageName = "InGame_Map.pag";


constexpr uint32_t kChunkLayer = 0x18020;
constexpr uint32_t kChunkMenu = 0x18010;
constexpr uint32_t kChunkItem = 0x18011;
constexpr uint32_t kChunkPicture = 0x18022;
constexpr uint32_t kChunkText = 0x18023;
constexpr uint32_t kChunkString = 0x1800B;
constexpr uint32_t kChunkPolygon = 0x18009;

// Colours as the data stores them: bytes B G R A (findings/30 s.4).
constexpr uint32_t kGreen = 0xFF00FF00;   // menu items (#00FF00)
constexpr uint32_t kYellow = 0xFFFFF110;  // the selected item (#FFF110)
constexpr uint32_t kCyan = 0xFF00FFF7;    // titles, messages, prompts (#00FFF7)
constexpr uint32_t kFadedGreen = 0x8000FF00;  // the tabs beside the current one: half see-through

// Text justification codes (horizontal): 0 left, 1 right, 4 centre.
constexpr uint32_t kLeft = 0, kRight = 1, kCentre = 4;
// Vertical: every text in the game's pages has 2 (top: a text's lines hang
// from its box's top).
constexpr uint32_t kTop = 2;

// The card's glass pictures, the game's own three shapes (found by name from
// any page: the small and square ones are in package b4c85fe7, loaded all
// the time; the large one in every in-game menus package and the main
// menus' package): 4:1 (the save list's panels), 2:1 (the in-game glass
// panel), 1:1 (the question box). options_menu.cpp shows the one closest to
// the card's shape of the moment.
constexpr std::string_view kCardSprites[3] = {"FE_Common_GlassPanel_Rectangle_Small.tga",
                                              "FE_Common_GlassPanel_Rectangle_Large.tga",
                                              "FE_Common_GlassPanel_Square.tga"};
constexpr int kCardAspect[3] = {4, 2, 1};  // width : height of each
// A picture element's draw mode (the u32 after its box): 1 = stretched to its
// box, 0 = at its picture's own size, hanging from the box's top.
constexpr uint32_t kStretchToBox = 1;
// THE HEADINGS' LINES (2026-12-15, playtest: the headings "look bad and
// almost like an option"): a heading is centred with a line from it to the
// glass's edge on each side, drawn with the game's own HUD meter bar
// (HUD_Meter_Border_Center.tga: a cyan glass bar, from an in-game menus
// package; HeadingLineSprite below). Two pictures per row slot, OptHeadL<r> /
// OptHeadR<r>, hidden unless the slot shows a heading (options_menu.cpp
// places and stretches them).
constexpr std::string_view kHeadingLineSprite = "PortHeadingLine.tga";
const std::vector<uint8_t>& HeadingLineSprite();
constexpr uint32_t kGlassColour = 0xC8FFFFFF;  // white, 78 % opaque: the in-game glass panel's
constexpr int kShift = kGlassShift;             // options_page.h

// ---------------------------------------------------------------------------
// The layout, in Scrooby units (640 x 480, y up, (x, y) = bottom-left).
// TWO GLASS PANELS (2026-10-11): the game's own glass panel (500 x 354, at
// x 70-570 in the original) moves LEFT by kShift, and a glass CARD stands
// beside it on the right (options_page.h kCard*): the selected row's value,
// description, warning and picture. Together they are centred on the 16:9
// picture (x -107-747: past the 4:3 canvas x 0-640, drawn by the game at
// 1280 x 720 always; the map screen's strip uses it too, x -150-790), the
// same margin left and right; the main menu's purple frame leaves that room
// too. The original glass page (shared with the pause menu) is moved by
// options_menu.cpp while the screen is up; the main menu's copy is drawn by
// this page (backdrop).
// The game's own "Paused" title sits at y ~356, its "Back" prompt at y 42-69.
// ---------------------------------------------------------------------------
constexpr int kTabY = 312;                          // the row of tabs
// Three tab names: the current one in the middle (yellow), the previous and
// next ones (wrapping around) beside it, faded: there is more to either side.
constexpr int kTabCentreX[3] = {190 + kShift, 320 + kShift, 450 + kShift};  // previous, current, next
constexpr int kTabWidth = 130;
constexpr int kShoulderCentreX[2] = {105 + kShift, 540 + kShift};  // LB / RB pictures
constexpr int kRowTopY = 270;                       // row 0's y
constexpr int kRowStep = 30;                        // rows are this far apart (the pause menu's: 35)
// A ROW = the name at the glass's left (left aligned) and the value at its
// right (right aligned), the glass's whole width between them (2026-10-11,
// a playtest: centred columns with arrows beside the value left odd gaps).
// No arrows: A (or left / right) changes the value; the selected row jumps.
constexpr int kRowLeft = 100 + kShift, kRowRight = kRowValueRight;  // glass x 70-570, 30 inside
constexpr int kLabelX = kRowLeft, kLabelWidth = 250;
constexpr int kValueWidth = kRowValueWidth, kValueX = kRowRight - kValueWidth;
constexpr int kStarSize = 32;                       // the star pictures (shrunk by options_menu.cpp)
constexpr int kStarStep = 24;                       // 24 apart, the last one ending at the row's right
constexpr int kStarAboveRow = 3;
constexpr int kStarsX = kRowRight - kStarSize - kStarStep * (kStars - 1);
constexpr int kArrowSize = 32;                      // the map's arrow picture (page markers)
constexpr int kLineHeight = 36;                     // a text line's box (the game's rows)
// PAGES (a tab with more than kRows rows): in the button prompts' line
// (Back left, Select right; the middle is free), centred on the glass:
// "1/2" with a small arrow each side (the map's arrow, turned and shrunk
// by options_menu.cpp), the one with nothing that way faded. (First beside
// the glass, then a row of its own under the rows: too much room.)
constexpr int kGlassCentreX = 320 + kShift;
constexpr int kPageMarkersY = 38;                   // the text's box (prompts: y 42-69)
constexpr int kPageArrowY = 40;
constexpr int kPageArrowDX = 34;                    // each arrow's centre from the text's
constexpr int kPageTextWidth = 60;
// THE CARD (options_page.h kCard*): its elements are made here at some
// place; options_menu.cpp sizes the glass and places the texts while the
// screen is up (the card fits its contents).
//   OptCardSmall / OptCardLarge / OptCardSquare  the glass (one shown)
//   OptCardValue  the selected value (or the row's name), yellow
//   OptGuide      the Brightness row's guide (the original's calibration
//                 grey scale; a picture is drawn at its own size, 320 x 64
//                 units here, shrunk by options_menu.cpp)
//   OptDesc       the description (cyan, small print), lines hang from the top
//   OptWarn       the warning (yellow, small print)
constexpr int kGuideWidth = 320, kGuideHeight = 36;

std::atomic<bool> g_patched{false};

// ---------------------------------------------------------------------------
// Element fields (offsets from the end of the element's name; findings/30
// s.1 and tools/scrooby_dump.py): u32 version, i32 x, y, w, h, u8, then for
// texts u32 horizontal / vertical justify, u32 colour (B G R A), ...
// ---------------------------------------------------------------------------
void SetBox(Node& n, int x, int y, int w, int h) {
  const size_t e = pure3d::NameEnd(n);
  pure3d::SetNodeLe32(n, e + 4, uint32_t(x));
  pure3d::SetNodeLe32(n, e + 8, uint32_t(y));
  pure3d::SetNodeLe32(n, e + 12, uint32_t(w));
  pure3d::SetNodeLe32(n, e + 16, uint32_t(h));
}
void SetJustify(Node& text, uint32_t horizontal) {
  pure3d::SetNodeLe32(text, pure3d::NameEnd(text) + 21, horizontal);
}
void SetVerticalJustify(Node& text, uint32_t vertical) {
  pure3d::SetNodeLe32(text, pure3d::NameEnd(text) + 25, vertical);
}
// A one-frame picture element showing another picture (by name): its data
// = name, u32 version, x, y, w, h, u32 frames, u8, u32 justify, u32 colour,
// u32, f32, u32 count, then `count` picture names (tools/scrooby_dump.py).
// Returns false if it isn't a one-name picture.
bool SetPictureSprite(Node& picture, std::string_view sprite) {
  const size_t count_at = pure3d::NameEnd(picture) + 41;
  if (picture.data.size() < count_at + 5 || pure3d::NodeLe32(picture, count_at) != 1) return false;
  const size_t name_at = count_at + 4;
  const size_t name_end = name_at + 1 + picture.data[name_at];
  if (name_end > picture.data.size()) return false;
  Bytes data(picture.data.begin(), picture.data.begin() + long(name_at));
  const Bytes name = pure3d::PaddedString(sprite);
  data.insert(data.end(), name.begin(), name.end());
  data.insert(data.end(), picture.data.begin() + long(name_end), picture.data.end());
  picture.data = std::move(data);
  return true;
}
// The same for a picture with several frames: `sprites` in order (frame 0
// first; the page's code picks one with scrooby::SetFrame).
bool SetPictureSprites(Node& picture, const std::vector<std::string>& sprites) {
  const size_t count_at = pure3d::NameEnd(picture) + 41;
  if (picture.data.size() < count_at + 5 || pure3d::NodeLe32(picture, count_at) != 1 || sprites.empty()) {
    return false;
  }
  const size_t name_at = count_at + 4;
  const size_t name_end = name_at + 1 + picture.data[name_at];
  if (name_end > picture.data.size()) return false;
  Bytes data(picture.data.begin(), picture.data.begin() + long(count_at));
  pure3d::PutLe32(data, uint32_t(sprites.size()));
  for (const std::string& s : sprites) {
    const Bytes name = pure3d::PaddedString(s);
    data.insert(data.end(), name.begin(), name.end());
  }
  data.insert(data.end(), picture.data.begin() + long(name_end), picture.data.end());
  picture.data = std::move(data);
  return true;
}
void SetTextColour(Node& text, uint32_t bgra_le) {
  // stored B G R A: as a little-endian u32 that's 0xAARRGGBB.
  pure3d::SetNodeLe32(text, pure3d::NameEnd(text) + 29, bgra_le);
}

// The first direct child with that chunk id (and name, when given).
Node* Child(Node& n, uint32_t id, std::string_view name = {}) {
  for (Node& k : n.children) {
    if (k.id == id && (name.empty() || pure3d::NodeName(k) == name)) return &k;
  }
  return nullptr;
}

// A text copy with a new name, box, justification and colour, showing the
// bank's "_Empty" string (the menu code writes its real string).
Node MakeText(const Node& text_template, const Node& empty_string, std::string_view name, int x,
              int y, int w, int h, uint32_t justify, uint32_t colour) {
  Node t = text_template;
  pure3d::SetNodeName(t, name);
  SetBox(t, x, y, w, h);
  SetJustify(t, justify);
  SetTextColour(t, colour);
  t.children = {empty_string};
  return t;
}

// What a page is built from: copies of the game's own elements (the in-game
// Options page's Dialogue row, star and "Paused" title, the map's arrow),
// plus what differs between the in-game page and the main menu's.
struct Parts {
  Node menu;          // the menu (its header; rows are added)
  Node row;           // a menu item: look {label text} + value {value text}
  Node label, value;  // the row's texts
  Node empty;         // the string every text starts with ("_Empty" of a loaded bank)
  Node title;         // the title text, kept as is
  Node star, arrow;   // pictures
  Node guide;         // the Brightness guide (the calibration screen's grey scale)
  std::vector<Node> backdrop;  // drawn first (the main menu's glass panel, cogs, hinge)
  // The Achievements screen's sprites (achievements.h MenuSprites): one per
  // achievement in list order, then the grey ones in the same order (not
  // earned yet). Empty = no list.
  std::vector<std::string> ach_icons, ach_greys;
  std::string_view list_glass;  // the glass of the list's cards
  // The Players screen's device pictures (players_setup.h MenuSprites), in
  // Picture order: one picture element shows any of them (SetFrame).
  std::vector<std::string> ply_pics;
  // The glass panel's hinge (teal bracket + wrench, top left), copied onto
  // our page as PlyHinge AFTER the cards: the original sits on the glass
  // page, drawn before ours, so player 1's card covered it. In game: the
  // Hinge of InGame_NV_GlassPanel.pag; main menu: the PS2 Options page's
  // OptionsMenu_PanelHinge. Empty = no copy.
  Node ply_hinge;
};

// THE ACHIEVEMENTS LIST (achievements_screen.h; the contract with
// options_menu.cpp, which fills, tints and scrolls them): kAchCards glass
// CARDS stacked down the page, like the save list's panels (FE_GameSlot:
// FE_Common_GlassPanel_Rectangle_Small stretched to 388 x 111, a picture,
// texts) but wider and lower, one achievement each (page units, y up):
//   AchHeading       "Achievements", above the cards (the screen's title)
//   AchUp / AchDown  the list's arrows, beside the first / last card
//   AchCard<k>       the glass (kAchCardW x kAchCardH, from x kAchCardX)
//   AchCardIcon<k>   the picture, one FRAME per achievement (SetFrame), then
//                    one per achievement in grey; its round frame is part of it
//   AchCardName<k>   its name (line 1, left)
//   AchCardState<k>  "Earned 29 Sep 2026" / "Locked" (line 1, right)
//   AchCardDesc<k>   its text (line 2, small print)
//   AchTotal         "27 of 48 earned", in the prompts' line, across from Back
// The texts' boxes here are where they sit at full size; options_menu.cpp
// scales the small ones and moves them so they keep their left / right edge.
// (Sizes and places: options_page.h THE ACHIEVEMENTS LIST.)
constexpr int kAchTextX = kAchTextLeft;
constexpr uint32_t kAchGlassColour = 0xDCFFFFFF;  // as the save list's panels (#ffffffdc)

// The sprites themselves (top-level chunks for RebuildProject's `extra`),
// and their names into `parts`.
// THE CARDS' GLASS (2026-12-11): the game's LARGE glass picture
// (FE_Common_GlassPanel_Rectangle_Large.tga, 256 x 128, 2:1), not the small
// one (256 x 64, 4:1) the cards had: stretched to a card (~520 x 100 pixels at
// 720p, ~780 x 150 at 1080p, 5:1 / 6:1) the small one's 64 rows drew a thick,
// blurry rim and stair-stepped corners. The large one has twice the rows for
// the same height: its rim and edges stay thin and sharp; its shape doesn't
// match the cards (squeezed in height), which shows less than the blur did.
// (The game's own pictures only: no glass of the port's own.)
constexpr std::string_view kCardGlass = kCardSprites[1];
// The same glass laid out for the list's cards (GlassFromGame below), in the in-game
// packages.
constexpr std::string_view kListGlassSprite = "PortListGlass.tga";
std::vector<Bytes> AchievementSprites(Parts* parts) {
  std::vector<Bytes> chunks;
  for (const achievements::MenuSprite& s : achievements::MenuSprites()) {
    chunks.push_back(s.chunk);
    (s.grey ? parts->ach_greys : parts->ach_icons).push_back(s.name);
  }
  return chunks;
}

// The Players screen's pictures (top-level chunks); `parts` notes that the
// cards can be built.
std::atomic<bool> g_players_cards{false};
std::vector<Bytes> PlayersSprites(Parts* parts) {
  std::vector<Bytes> chunks;
  for (const players_setup::Sprite& s : players_setup::MenuSprites()) chunks.push_back(s.chunk);
  parts->ply_pics.clear();
  if (!chunks.empty()) {
    parts->ply_pics.push_back(players_setup::CardBackName());
    g_players_cards = true;
  }
  return chunks;
}

// THE PLAYERS SCREEN (players/players_setup.h; the contract with
// options_menu.cpp, which fills and shows them; places options_page.h):
//   PlyBack<k>      the card's opaque teal backing (players_setup.h)
//   PlyCard<k>      the game's glass over it, at 60 % (the sheen)
//   PlyRing<k>      the selection ring round it (frames: yellow = selected,
//                   players 1-4's colours = the controller being moved)
//   PlyPic<k>       the device picture (frames: players_setup.h Picture)
//   PlyPairKeys / PlyPairPad  player 1's card only: the keyboard and the
//                   controller side by side (options_page.h kPlyPair*),
//                   shown instead of PlyPic0 while player 1 has a controller
//   PlyAura<k>      the glow of the player's colour from the card's outer
//                   corner (over the glass; players_setup.h AuraName)
//   PlyTitle<k>     the player's number, big, in that corner
//   PlyInfo<k>      the device's name / "Press any button to join" /
//                   whose a controller is while choosing (centred, small)
//   PlyStyle<k>     its button pictures ("DualSense"; only with
//                   a controller: LB / RB change them; centred, small)
//   PlyLeft<k> / PlyRight<k>  the chooser's arrows beside the picture (the
//                   map's arrow, turned by options_menu.cpp)
//   PlyPrompt<i>    the prompt row under the panel ("<A> Move Controller")
//   PlyHinge        the panel's hinge again, over the cards (Parts::ply_hinge;
//                   at the hinge's own place: the Players screen keeps the
//                   panel centred, so (57, 310) in both menus)
constexpr uint32_t kPlyGlassColour = 0x99FFFFFF;  // the glass over the backing (60 %)
void AddPlayersCards(const Parts& p, std::vector<Node>& elements) {
  if (p.ply_pics.empty()) return;
  auto picture = [&](std::string name, const std::vector<std::string>& sprites, int x, int y, int w, int h,
                     uint32_t colour) {
    Node n = p.arrow;
    pure3d::SetNodeName(n, name);
    if (!(sprites.size() == 1 ? SetPictureSprite(n, sprites[0]) : SetPictureSprites(n, sprites))) return false;
    SetBox(n, x, y, w, h);
    pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 29, colour);
    pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 20, kStretchToBox);
    elements.push_back(std::move(n));
    return true;
  };
  for (int k = 0; k < 4; ++k) {
    const int x = kPlyCardX[k % 2], top = kPlyCardTop[k / 2], bottom = top - kPlyCardH;
    const int m = kPlyRingMargin;
    if (!picture(fmt::format("PlyBack{}", k), {players_setup::CardBackName()}, x, bottom, kPlyCardW, kPlyCardH,
                 0xFFFFFFFF) ||
        !picture(fmt::format("PlyCard{}", k), {std::string(kCardSprites[0])}, x, bottom, kPlyCardW, kPlyCardH,
                 kPlyGlassColour) ||
        !picture(fmt::format("PlyAura{}", k), {players_setup::AuraName(k)}, x, bottom, kPlyCardW, kPlyCardH,
                 0xFFFFFFFF) ||
        !picture(fmt::format("PlyRing{}", k), players_setup::RingFrames(), x - m, bottom - m, kPlyCardW + 2 * m,
                 kPlyCardH + 2 * m, 0xFFFFFFFF) ||
        !picture(fmt::format("PlyPic{}", k), players_setup::PictureFrames(k), x + (kPlyCardW - kPlyPicSide) / 2,
                 top - kPlyPicCentre[k / 2] - kPlyPicSide / 2, kPlyPicSide, kPlyPicSide, 0xFFFFFFFF)) {
      return;
    }
    if (k == 0) {  // player 1's pair (keys left, controller right)
      const int cx = x + kPlyPairCentreX, cy = top - kPlyPicCentre[0];
      const int y0 = cy - kPlyPairSide / 2;
      if (!picture("PlyPairKeys", players_setup::PictureFrames(0), cx - kPlyPairGap / 2 - kPlyPairSide, y0,
                   kPlyPairSide, kPlyPairSide, 0xFFFFFFFF) ||
          !picture("PlyPairPad", players_setup::PictureFrames(0), cx + kPlyPairGap / 2, y0, kPlyPairSide,
                   kPlyPairSide, 0xFFFFFFFF)) {
        return;
      }
    }
    for (int side = 0; side < 2; ++side) {
      Node a = p.arrow;
      pure3d::SetNodeName(a, side == 0 ? fmt::format("PlyLeft{}", k) : fmt::format("PlyRight{}", k));
      const int ax = side == 0 ? x + kPlyArrowInset : x + kPlyCardW - kPlyArrowInset - kPlyArrowSide;
      SetBox(a, ax, top - kPlyPicCentre[k / 2] - kPlyArrowSide / 2, kPlyArrowSide, kPlyArrowSide);
      elements.push_back(std::move(a));
    }
    {  // the number: in the outer corner (options_menu.cpp sizes it)
      const int cx = k % 2 == 0 ? x + kPlyNumberInset : x + kPlyCardW - kPlyNumberInset;
      elements.push_back(MakeText(p.label, p.empty, fmt::format("PlyTitle{}", k), cx - 30,
                                  top - kPlyNumberCentreY[k / 2] - kLineHeight / 2, 60, kLineHeight, kCentre, kGreen));
    }
    elements.push_back(MakeText(p.label, p.empty, fmt::format("PlyInfo{}", k), x, top - kPlyInfoTop[k / 2] - kLineHeight,
                                kPlyCardW, kLineHeight, kCentre, kGreen));
    elements.push_back(MakeText(p.label, p.empty, fmt::format("PlyStyle{}", k), x, top - kPlyStyleTop[k / 2] - kLineHeight,
                                kPlyCardW, kLineHeight, kCentre, kCyan));
  }
  for (int i = 0; i < kPlyPrompts; ++i) {
    elements.push_back(MakeText(p.label, p.empty, fmt::format("PlyPrompt{}", i), 0, kPlyPromptTop - kLineHeight,
                                200, kLineHeight, kCentre, kCyan));
  }
  if (p.ply_hinge.id == kChunkPicture) {
    Node hinge = p.ply_hinge;
    pure3d::SetNodeName(hinge, "PlyHinge");
    SetBox(hinge, 57, 310, 100, 150);
    elements.push_back(std::move(hinge));
  }
}

// THE ONLINE LOBBY's elements (options_page.h THE ONLINE LOBBY).
constexpr uint32_t kLobPanelColour = 0x8CFFFFFF;  // the panels' glass (55 %)
constexpr uint32_t kLobRowColour = 0xB4FFFFFF;    // a row's glass over it (70 %)
void AddLobby(const Parts& p, std::vector<Node>& elements) {
  if (p.ply_pics.empty()) return;  // (the Players screen's pictures: the ring comes from them)
  auto picture = [&](std::string name, const std::vector<std::string>& sprites, int x, int y, int w, int h,
                     uint32_t colour) {
    Node n = p.arrow;
    pure3d::SetNodeName(n, name);
    if (!(sprites.size() == 1 ? SetPictureSprite(n, sprites[0]) : SetPictureSprites(n, sprites))) return;
    SetBox(n, x, y, w, h);
    pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 29, colour);
    pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 20, kStretchToBox);
    elements.push_back(std::move(n));
  };
  // Rows: the save list's wide glass (4:1, about their shape). Panels: the
  // SQUARE glass (about theirs): the wide one stretched over a near-square
  // panel looked blurry (playtest, 2026-12-05).
  const std::string glass(kCardSprites[0]);
  const std::string panel_glass(kCardSprites[2]);
  const int panel_h = kLobPanelTop - kLobPanelBottom;
  picture("LobPanelP", {panel_glass}, kLobPlayersX, kLobPanelBottom, kLobPlayersW, panel_h, kLobPanelColour);
  auto text = [&](std::string name, int x, int y, int w, uint32_t justify, uint32_t colour) {
    elements.push_back(MakeText(p.label, p.empty, std::move(name), x, y, w, kLineHeight, justify, colour));
  };
  text("LobGame", 320 - 400, kLobGameY - kLineHeight, 800, kCentre, kYellow);
  text("LobLine", 320 - 400, kLobLineY - kLineHeight, 800, kCentre, kCyan);
  const int px = kLobPlayersX + kLobRowInset, pw = kLobPlayersW - 2 * kLobRowInset;
  text("LobPlayersHead", px, kLobHeadTop - kLineHeight, 200, kLeft, kCyan);
  text("LobCount", px + pw - 200, kLobHeadTop - kLineHeight, 200, kRight, kCyan);
  for (int k = 0; k < 4; ++k) {
    const int top = kLobRowsTop - kLobRowStep * k, bottom = top - kLobRowH;
    picture(fmt::format("LobRow{}", k), {glass}, px, bottom, pw, kLobRowH, kLobRowColour);
    text(fmt::format("LobNum{}", k), px + 4, bottom + (kLobRowH - kLineHeight) / 2, 40, kCentre, kGreen);
    text(fmt::format("LobName{}", k), px + 52, top - 32, pw - 200, kLeft, kYellow);
    text(fmt::format("LobSub{}", k), px + 52, bottom - 4, pw - 200, kLeft, kCyan);
    text(fmt::format("LobTag{}", k), px + pw - 160, bottom + (kLobRowH - kLineHeight) / 2, 148, kRight, kGreen);
  }
  // The settings' rows (in a level, the second tab), in the same panel.
  for (int i = 0; i < kLobRuleRows; ++i) {
    const int bottom = kLobRuleTop - kLobRuleStep * i - kLobRuleH;
    picture(fmt::format("LobRule{}", i), {glass}, px, bottom, pw, kLobRuleH, kLobRowColour);
    text(fmt::format("LobRuleName{}", i), px + 8, bottom, pw / 2, kLeft, kCyan);
    text(fmt::format("LobRuleValue{}", i), px + pw / 2, bottom, pw / 2 - 8, kRight, kYellow);
  }
  text("LobNote", px, kLobRowsTop - 3 * kLobRowStep - kLobRowH, pw, kLeft, kCyan);
  // The tabs' line: LB  Players  Settings  RB.
  const int tab_y = kLobGameY - kLineHeight;
  text("LobTabLB", 90, tab_y, 60, kCentre, kCyan);
  text("LobTab0", 140, tab_y, 180, kCentre, kYellow);
  text("LobTab1", 320, tab_y, 180, kCentre, kCyan);
  text("LobTabRB", 490, tab_y, 60, kCentre, kCyan);
}

// The in-game Options page's parts (`page` = InGame_Options_XENON.pag,
// `map` = InGame_Map.pag of the same project).
bool CutInGameParts(Node& page, const Node& map, Parts* parts, std::string* error) {
  Node* layer = Child(page, kChunkLayer);
  Node* menu = layer ? Child(*layer, kChunkMenu, kMenuName) : nullptr;
  Node* paused = layer ? Child(*layer, kChunkText, "Paused") : nullptr;
  Node* star = layer ? Child(*layer, kChunkPicture, "DialogueStar1") : nullptr;
  if (!menu || !paused || !star || menu->children.size() < 4) {
    *error = "the Options page isn't laid out as expected";
    return false;
  }
  // The row template: the Dialogue row (item -> look {label} + value {text}).
  const Node& row = menu->children[0];
  if (row.children.size() != 2 || row.children[0].children.size() != 1 ||
      row.children[1].children.size() != 1) {
    *error = "the Options rows aren't label + value";
    return false;
  }
  parts->label = row.children[0].children[0];
  parts->value = row.children[1].children[0];
  if (parts->label.id != kChunkText || parts->value.id != kChunkText ||
      parts->value.children.empty() || parts->value.children[0].id != kChunkString) {
    *error = "the Options row texts aren't as expected";
    return false;
  }
  parts->empty = parts->value.children[0];  // ingame "_Empty"
  parts->row = row;
  parts->menu = *menu;
  parts->menu.children.clear();
  parts->title = *paused;  // the screen action writes "P1 Paused" into it
  parts->star = *star;
  // The arrow picture, out of the map screen's page.
  for (const Node& l : map.children) {
    for (const Node& e : l.children) {
      if (e.id == kChunkPicture && pure3d::NodeName(e) == "TitleArrowLeft") parts->arrow = e;
    }
  }
  if (parts->arrow.id != kChunkPicture) {
    *error = "no map arrow picture";
    return false;
  }
  return true;
}

// The page's elements (the contract with options_menu.cpp: options_page.h).
std::vector<Node> BuildElements(const Parts& p) {
  std::vector<Node> elements = p.backdrop;
  // The card's glass first (under its texts): copies of the map's arrow
  // showing the glass pictures instead, each at its own shape.
  constexpr const char* kCardNames[3] = {"OptCardSmall", "OptCardLarge", "OptCardSquare"};
  for (int i = 0; i < 3; ++i) {
    Node card = p.arrow;
    pure3d::SetNodeName(card, kCardNames[i]);
    if (SetPictureSprite(card, kCardSprites[i])) {
      const int h = kCardWidth / kCardAspect[i];
      SetBox(card, kCardX, kCardCentreY - h / 2, kCardWidth, h);
      pure3d::SetNodeLe32(card, pure3d::NameEnd(card) + 29, kGlassColour);
      // Stretched to its box: the field after the box is 1 on the game's
      // glass panels and cogs (drawn at their box's size), 0 on the map's
      // arrow and the calibration grey scale (drawn at their picture's own
      // size: a 256 x 256 glass drew 257 units wide in a 210 box; photo,
      // 2026-10-11). tools/scrooby_dump.py calls it "frames".
      pure3d::SetNodeLe32(card, pure3d::NameEnd(card) + 20, kStretchToBox);
      elements.push_back(std::move(card));
    }
  }
  // The Achievements list (hidden unless the screen is in that mode).
  if (!p.ach_icons.empty()) {
    auto picture = [&](std::string name, const std::vector<std::string>& sprites, int x, int y, int w, int h,
                       uint32_t colour) {
      Node n = p.arrow;
      pure3d::SetNodeName(n, name);
      if (!(sprites.size() == 1 ? SetPictureSprite(n, sprites[0]) : SetPictureSprites(n, sprites))) return;
      SetBox(n, x, y, w, h);
      pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 29, colour);
      pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 20, kStretchToBox);
      elements.push_back(std::move(n));
    };
    elements.push_back(MakeText(p.label, p.empty, "AchHeading", 320 - 150, kAchHeadingY, 300, kLineHeight, kCentre,
                                kYellow));
    // The list's own arrows (the map's arrow, as the Options list's markers),
    // beside the first and last card: more above / below.
    {
      const int last_bottom = kAchCardsTop - kAchCardStep * (kAchCards - 1) - kAchCardH;
      for (const auto& [name, y] : {std::pair{"AchUp", kAchCardsTop - kArrowSize}, std::pair{"AchDown", last_bottom}}) {
        Node a = p.arrow;
        pure3d::SetNodeName(a, name);
        SetBox(a, kAchArrowX, y, kArrowSize, kArrowSize);
        elements.push_back(std::move(a));
      }
    }
    elements.push_back(MakeText(p.label, p.empty, "AchTotal", kAchTotalRight - 300, kAchTotalY, 300, kLineHeight, kRight,
                                kCyan));
    std::vector<std::string> pictures = p.ach_icons;
    pictures.insert(pictures.end(), p.ach_greys.begin(), p.ach_greys.end());
    for (int k = 0; k < kAchCards; ++k) {
      const int top = kAchCardsTop - kAchCardStep * k, bottom = top - kAchCardH;
      picture(fmt::format("AchCard{}", k), {std::string(p.list_glass)}, kAchCardX, bottom, kAchCardW, kAchCardH,
              kAchGlassColour);
      const int icon_y = bottom + (kAchCardH - kAchIconSide) / 2;
      picture(fmt::format("AchCardIcon{}", k), pictures, kAchIconX, icon_y, kAchIconSide, kAchIconSide, 0xFFFFFFFF);
      elements.push_back(MakeText(p.label, p.empty, fmt::format("AchCardName{}", k), kAchTextX, top - 38,
                                  kAchTextRight - kAchTextX, kLineHeight, kLeft, kGreen));
      elements.push_back(MakeText(p.label, p.empty, fmt::format("AchCardState{}", k), kAchTextRight - 260, top - 38,
                                  260, kLineHeight, kRight, kYellow));
      elements.push_back(MakeText(p.label, p.empty, fmt::format("AchCardDesc{}", k), kAchTextX, top - 66,
                                  kAchTextRight - kAchTextX, kLineHeight, kLeft, kCyan));
    }
  }
  // The Players screen's cards (hidden unless the screen is in that mode).
  AddPlayersCards(p, elements);
  // The online lobby (hidden unless the Players screen is in that mode).
  AddLobby(p, elements);
  // The menu: kRows rows, each a copy of the Dialogue row.
  Node menu = p.menu;
  for (int r = 0; r < kRows; ++r) {
    const int y = kRowTopY - kRowStep * r;
    Node item = p.row;
    pure3d::SetNodeName(item, fmt::format("OptRow{}", r));
    item.children[0].children[0] = MakeText(p.label, p.empty, fmt::format("OptLabel{}", r),
                                            kLabelX, y, kLabelWidth, kLineHeight, kLeft, kGreen);
    item.children[1].children[0] = MakeText(p.value, p.empty, fmt::format("OptValue{}", r),
                                            kValueX, y, kValueWidth, kLineHeight, kRight, kGreen);
    menu.children.push_back(std::move(item));
  }
  elements.push_back(std::move(menu));
  // The title moves with the glass.
  {
    Node title = p.title;
    const size_t e = pure3d::NameEnd(title);
    SetBox(title, int(pure3d::NodeLe32(title, e + 4)) + kShift, int(pure3d::NodeLe32(title, e + 8)),
           int(pure3d::NodeLe32(title, e + 12)), int(pure3d::NodeLe32(title, e + 16)));
    elements.push_back(std::move(title));
  }
  constexpr const char* kTabNames[3] = {"OptTabPrev", "OptTab", "OptTabNext"};
  for (int t = 0; t < 3; ++t) {
    elements.push_back(MakeText(p.label, p.empty, kTabNames[t], kTabCentreX[t] - kTabWidth / 2,
                                kTabY, kTabWidth, kLineHeight, kCentre,
                                t == 1 ? kYellow : kFadedGreen));
  }
  for (int s = 0; s < 2; ++s) {
    elements.push_back(MakeText(p.label, p.empty, s == 0 ? "OptTabLB" : "OptTabRB",
                                kShoulderCentreX[s] - 25, kTabY, 50, kLineHeight, kCentre, kGreen));
  }
  for (int r = 0; r < kRows; ++r) {
    for (int k = 0; k < kStars; ++k) {
      Node s = p.star;
      pure3d::SetNodeName(s, fmt::format("OptStar{}_{}", r, k));
      SetBox(s, kStarsX + kStarStep * k, kRowTopY - kRowStep * r + kStarAboveRow, kStarSize, kStarSize);
      elements.push_back(std::move(s));
    }
  }
  // The headings' lines (kHeadingLineSprite above): a box of
  // kHeadingLineBoxW x kHeadingLineBoxH units, stretched at run time.
  if (!HeadingLineSprite().empty()) {
    for (int r = 0; r < kRows; ++r) {
      for (int side = 0; side < 2; ++side) {
        Node n = p.arrow;
        pure3d::SetNodeName(n, fmt::format("{}{}", side == 0 ? "OptHeadL" : "OptHeadR", r));
        if (!SetPictureSprite(n, kHeadingLineSprite)) break;
        SetBox(n, kLabelX, kRowTopY - kRowStep * r, kHeadingLineBoxW, kHeadingLineBoxH);
        pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 29, 0xFFFFFFFF);
        pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 20, kStretchToBox);
        elements.push_back(std::move(n));
      }
    }
  }
  // The page markers, in the prompts' line.
  for (int side = 0; side < 2; ++side) {
    Node a = p.arrow;
    pure3d::SetNodeName(a, side == 0 ? "OptPageUp" : "OptPageDown");
    const int centre = kGlassCentreX + (side == 0 ? -kPageArrowDX : kPageArrowDX);
    SetBox(a, centre - kArrowSize / 2, kPageArrowY, kArrowSize, kArrowSize);
    elements.push_back(std::move(a));
  }
  elements.push_back(MakeText(p.label, p.empty, "OptPage", kGlassCentreX - kPageTextWidth / 2,
                              kPageMarkersY, kPageTextWidth, kLineHeight, kCentre, kCyan));
  // The card's contents.
  constexpr int kInsideX = kCardX + kCardPadding, kInsideWidth = kCardWidth - 2 * kCardPadding;
  elements.push_back(MakeText(p.label, p.empty, "OptCardValue", kInsideX, kCardCentreY,
                              kInsideWidth, kLineHeight, kCentre, kYellow));
  if (p.guide.id == kChunkPicture) {
    Node g = p.guide;
    pure3d::SetNodeName(g, "OptGuide");
    SetBox(g, kCardX + kCardWidth / 2 - kGuideWidth / 2, kCardCentreY, kGuideWidth, kGuideHeight);
    elements.push_back(std::move(g));
  }
  for (const auto& [name, colour] : {std::pair{"OptDesc", kCyan}, std::pair{"OptWarn", kYellow}}) {
    Node t = MakeText(p.label, p.empty, name, kInsideX, kCardCentreY, kInsideWidth, kLineHeight,
                      kCentre, colour);
    SetVerticalJustify(t, kTop);
    elements.push_back(std::move(t));
  }
  return elements;
}

// The project `project_name` of a package with some of its pages changed:
// `edit(page name, page node)` returns false to fail, and is only called for
// the pages in `pages`. `extra` = top-level chunks put before the project
// (pictures it needs). Everything else is copied byte for byte. Returns
// false if the project or one of the pages isn't there.
using PageEdit = std::function<bool(std::string_view name, Node& page)>;
bool RebuildProject(const Bytes& original, std::string_view project_name,
                    const std::vector<std::string_view>& pages, const PageEdit& edit,
                    const std::vector<Bytes>& extra, Bytes* patched) {
  using pure3d::Chunk;
  Chunk root;
  std::vector<Chunk> top;
  if (!pure3d::Parse(original, &root, &top)) return false;
  Bytes body;
  size_t edited = 0;
  bool project_found = false;
  for (const Chunk& c : top) {
    const bool host = !project_found && c.id == pure3d::kChunkProject &&
                      pure3d::NameOf(original, c) == project_name;
    if (!host) {
      const Bytes chunk = pure3d::Copy(original, c);
      body.insert(body.end(), chunk.begin(), chunk.end());
      continue;
    }
    project_found = true;
    for (const Bytes& e : extra) body.insert(body.end(), e.begin(), e.end());
    Bytes project_children;
    for (const Chunk& k : pure3d::ChildrenOf(original, c)) {
      Bytes chunk;
      const std::string_view name = pure3d::NameOf(original, k);
      if (k.id == pure3d::kChunkPage && std::find(pages.begin(), pages.end(), name) != pages.end()) {
        Node page = pure3d::ToNode(original, k);
        if (!edit(name, page)) return false;
        chunk = pure3d::ToBytes(page);
        ++edited;
      } else {
        chunk = pure3d::Copy(original, k);
      }
      project_children.insert(project_children.end(), chunk.begin(), chunk.end());
    }
    const Bytes project = pure3d::WithChildren(original, c, project_children);
    body.insert(body.end(), project.begin(), project.end());
  }
  if (!project_found || edited != pages.size()) return false;
  *patched = pure3d::WithChildren(original, root, body);
  return true;
}

// The in-game Options page and the map page of an in-game menus package.
bool FindInGamePages(const Bytes& d, Node* options, Node* map) {
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!pure3d::Parse(d, &root, &top)) return false;
  for (const pure3d::Chunk& c : top) {
    if (c.id != pure3d::kChunkProject || pure3d::NameOf(d, c) != kHostProject) continue;
    for (const pure3d::Chunk& k : pure3d::ChildrenOf(d, c)) {
      if (k.id != pure3d::kChunkPage) continue;
      if (pure3d::NameOf(d, k) == kPageName) *options = pure3d::ToNode(d, k);
      if (pure3d::NameOf(d, k) == kMapPageName) *map = pure3d::ToNode(d, k);
    }
  }
  return options->id == pure3d::kChunkPage && map->id == pure3d::kChunkPage;
}

// The calibration screen's grey scale (page GameStart_VideoCalibration of
// the main menus' package): its picture element, and the picture itself
// (for packages that don't have it).
constexpr std::string_view kMenusPackage = "package\\cdd70a8c.p3d";
constexpr std::string_view kGuideSprite = "FE_calibration_greyscale.tga";
bool CutGuide(const Bytes& menus, Node* picture, Bytes* sprite) {
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!pure3d::Parse(menus, &root, &top)) return false;
  for (const pure3d::Chunk& c : top) {
    if (c.id == pure3d::kChunkSprite && pure3d::NameOf(menus, c) == kGuideSprite) {
      *sprite = pure3d::Copy(menus, c);
    }
    if (c.id != pure3d::kChunkProject) continue;
    for (const pure3d::Chunk& k : pure3d::ChildrenOf(menus, c)) {
      if (k.id != pure3d::kChunkPage || pure3d::NameOf(menus, k) != "GameStart_VideoCalibration.pag") {
        continue;
      }
      Node page = pure3d::ToNode(menus, k);
      if (Node* layer = Child(page, kChunkLayer)) {
        if (Node* p = Child(*layer, kChunkPicture, "BrightnessScale")) *picture = *p;
      }
    }
  }
  return picture->id == kChunkPicture && !sprite->empty();
}

// ---------------------------------------------------------------------------
// In game: every in-game menus package (one per level group)
// ---------------------------------------------------------------------------

// THE PAUSE MENU'S "Achievements" (2026-10-25, achievements_screen.h): the
// two pause pages the pause state shows (InGame_Pause, one player:
// Resume, Missions, Tutorials, Options, Save, Quit; InGame_Pause2Player:
// ... Drop Out before Options) get a copy of OptionsItem right after it,
// renamed AchievementsItem (its words go in at run time: the in-game text
// bank has none). The items are spread over the same span as before (the
// first at y 280, the last at 70 at most): 35 apart (the game's) when they
// fit, closer when not (two players: 8 items, 30 apart).
constexpr std::string_view kPausePages[] = {"InGame_Pause.pag", "InGame_Pause2Player.pag"};
// DROP OUT LEAVES THE PAUSE MENU (2026-10-30, players/pause_drop_out.h): the
// two-player pause pages lose their "Drop Out" item (DropOutMenuItem, 4th);
// a player drops out with Back (Select) instead. The page without Save (the
// game's other pause screen, InGame_Pause_NoSave.scr) only loses the item:
// it gets no extras. The decisions still count Drop Out's place
// (achievements_screen.cpp ShiftPauseIndex puts it back in their numbers).
constexpr std::string_view kPauseNoSave2Player = "InGame_Pause2Player_NoSave.pag";
constexpr std::string_view kDropOutItem = "DropOutMenuItem";
std::atomic<bool> g_drop_out_removed{false}, g_drop_out_removed_no_save{false};
// THE ACHIEVEMENT CARD, ON THE MESSAGE BAR'S PAGE (InGame_MessageBar.pag:
// the game's pop-up at the bottom; achievements.cpp puts an earned
// achievement in the bar's queue). The bar's own wide glass and texts are
// hidden while one of ours is up and this card shows instead, so it is drawn
// by the game and slides with the bar's page (canvas units, y up; at 720p
// x = 160 + 1.5 u, y = 720 - 1.5 u: 520 x 100 pixels, 30 above the bottom):
//   AchPopGlass  the game's large glass (FE_Common_GlassPanel_Rectangle_Large: kCardGlass),
//                white at 78 %, x 147-493, y 20-87
//   AchBarIcon   the achievement's picture, one FRAME each (SetFrame), 49 x 49
//   AchPopTitle  "Achievement Unlocked" (cyan, small)
//   AchPopName   its name (yellow)
//   AchPopCount  a game message's counter ("1/13"), right side (cyan)
// The texts are placed and sized by achievements.cpp (it shrinks long names).
// (The bar's own glass: 600 x 180 at (20, -45), its lower part under the
// screen's edge; title at y 90, message at y 55.)
constexpr std::string_view kMessageBarPage = "InGame_MessageBar.pag";
constexpr int kPopX = 147, kPopY = 20, kPopW = 346, kPopH = 67;
// The disc behind a level-up's face, as a share of the face's box (the
// pocket display: the face fills ~70-75 % of its disc; 1.27 x 49 = 62 units
// still fits the 67-unit card).
constexpr float kDiscScale = 1.27f;
constexpr int kBarIconSide = 49, kBarIconX = kPopX + 9, kBarIconY = kPopY + (kPopH - kBarIconSide) / 2;
constexpr uint32_t kPopGlassColour = 0xC8FFFFFF;  // white at 78 %, as the in-game glass panel
constexpr int kPauseTopY = 280, kPauseLowestY = 70, kPauseStep = 35;
std::atomic<bool> g_pause_patched{false};

// Spreads a pause menu's items from y `top` down (35 apart, the game's
// step, or closer when they don't fit above y 70).
void SpacePauseItems(std::vector<Node>& items, int top) {
  int count = 0;
  for (const Node& n : items) count += n.id == kChunkItem;
  const int step = count > 1 ? std::min(kPauseStep, (top - kPauseLowestY) / (count - 1)) : kPauseStep;
  int i = 0;
  for (Node& item : items) {
    if (item.id != kChunkItem || item.children.empty() || item.children[0].children.empty()) continue;
    Node& text = item.children[0].children[0];
    const size_t e = pure3d::NameEnd(text);
    SetBox(text, int(pure3d::NodeLe32(text, e + 4)), top - step * i, int(pure3d::NodeLe32(text, e + 12)),
           int(pure3d::NodeLe32(text, e + 16)));
    ++i;
  }
}

// Takes "Drop Out" out of a two-player pause page's menu (true = it was there).
bool RemoveDropOut(Node& page) {
  Node* layer = Child(page, kChunkLayer);
  Node* menu = layer ? Child(*layer, kChunkMenu, "PauseMenu") : nullptr;
  if (!menu) return false;
  auto& items = menu->children;
  const auto drop = std::find_if(items.begin(), items.end(), [](const Node& n) {
    return n.id == kChunkItem && pure3d::NodeName(n) == kDropOutItem;
  });
  if (drop == items.end()) return false;
  items.erase(drop);
  return true;
}

bool AddPauseAchievements(Node& page) {
  Node* layer = Child(page, kChunkLayer);
  Node* menu = layer ? Child(*layer, kChunkMenu, "PauseMenu") : nullptr;
  if (!menu) return false;
  auto& items = menu->children;
  const auto options = std::find_if(items.begin(), items.end(), [](const Node& n) {
    return n.id == kChunkItem && pure3d::NodeName(n) == "OptionsItem";
  });
  if (options == items.end() || options->children.empty() || options->children[0].children.empty()) return false;
  // Drop Out goes (two players' page: pause_drop_out.h); Options moves up one.
  const bool drop_out = RemoveDropOut(page);
  // "Players" first, then "Achievements" (both after Options).
  Node players = *options;
  pure3d::SetNodeName(players, "PlayersItem");
  pure3d::SetNodeName(players.children[0].children[0], "PlayersValue");
  Node copy = *options;
  pure3d::SetNodeName(copy, "AchievementsItem");
  pure3d::SetNodeName(copy.children[0].children[0], "AchievementsValue");
  const auto at = items.insert(options + 1, players);
  items.insert(at + 1, copy);
  SpacePauseItems(items, kPauseTopY);
  if (drop_out) g_drop_out_removed = true;
  return true;
}

// CHARACTER PORTRAITS ON THE CARD (2026-12-11, ui/level_up_screen.h: a
// level-up card shows who levelled up). The game's own pictures, copied once
// a run from the player's own disc (never shipped):
//   * the mutants' = the enemy-info portraits of Crash's house (the tiki
//     face's screen): menu SPRITES EI_<name>.tga, 128 x 128 with a
//     see-through background, in the main menus' package (cdd70a8c): the
//     titans, the bosses and some ordinary enemies. A picture element sizes
//     every frame by its first one's picture (the achievements' are 64 x 64:
//     a 128 x 128 frame drew twice too big and off its box), so they get an
//     element of their own, AchBarPortrait, in the same box as AchBarIcon;
//   * Crash's = his HUD portrait MugshotCrash.tga, a TEXTURE (0x19000, not a
//     sprite: 0x19001 image > 0x19002 = u32 size + a palettized TGA, 64 x 64)
//     in the in-game menus packages: its TGA is wrapped as a sprite of our
//     own name (menu_pictures::MakeSprite) and becomes a frame of AchBarIcon
//     after the achievements' pictures (same size).
//   * the TITANS' HUD portraits (2026-12-12: the card's 3D titan looked
//     small; the round HUD face reads better) = textures "Mugshot<Name>.bmp"
//     (64 x 64, a 32-bit TGA, type 2) in each titan's own package (one per
//     template, spread over default.rcf: package\<hash>.p3d, Ratcicle's in
//     image\<hash>.p3d). Gathered once a run by name from every .p3d (about a
//     second), wrapped as sprites "PortMugshot<Name>.bmp" and added as more
//     AchBarIcon frames after Crash's. A titan's jacking behaviour holds its
//     portrait's NAME KEY (CJackingBehaviour +0x460, set by the template's
//     jackable_icon_texture, setter sub_8214E578; key = sub_82356F08: h = h x
//     0x1003F ^ char from 0), the very texture its HUD shows
//     (level_up_screen.cpp asks MugshotFrame(key)).
constexpr std::string_view kPortraitPrefix = "EI_";
constexpr std::string_view kMugshotPrefix = "Mugshot";
constexpr std::string_view kMugshotSpritePrefix = "Port";
constexpr std::string_view kCrashTexture = "MugshotCrash.tga";
constexpr std::string_view kCrashSprite = "PortMugshotCrash.tga";
constexpr std::string_view kCocoTexture = "MugshotCoco.tga";  // (2026-12-12) Coco's HUD face, same package, same kind
constexpr std::string_view kCocoSprite = "PortMugshotCoco.tga";
// (2026-12-12) The disc the HUD draws behind a POCKETED titan's face
// (CStoredActorDisplay set-up sub_8226E530: HUD_MIP_Icon.tga, a 64 x 64 glass
// disc with a light rim; same package, a texture): behind the face on a
// level-up card, element AchBarDisc.
constexpr std::string_view kDiscTexture = "HUD_MIP_Icon.tga";
constexpr std::string_view kDiscSprite = "PortHUD_MIP_Icon.tga";
constexpr std::string_view kMugshotPackage = "package\\7a8185b0.p3d";  // an in-game menus package
struct Portraits {
  std::vector<std::string> names;  // the EI sprites' names = AchBarPortrait's frames, in order
  std::vector<Bytes> chunks;       // their whole 0x19005 chunks
  Bytes crash;                     // Crash's portrait as a sprite (kCrashSprite; empty = none)
  Bytes coco;                      // Coco's (kCocoSprite; empty = none)
  Bytes disc;                      // the pocket display's disc (kDiscSprite; empty = none)
  // The titans' HUD portraits: sprite name, its chunk, the texture name's key.
  struct Mugshot {
    std::string sprite;
    Bytes chunk;
    uint64_t key;
  };
  std::vector<Mugshot> mugshots;
};
// The game's name key (sub_82356F08 with a start of 0): what a jacking
// behaviour keeps of its jackable_icon_texture.
uint64_t NameKey(std::string_view name) {
  uint64_t h = 0;
  for (char c : name) h = h * 0x1003F ^ uint64_t(int64_t(int8_t(c)));
  return h;
}
// A 0x19000 texture chunk's picture as a TGA (its 0x19001 image > 0x19002 =
// u32 size + the TGA file); empty if it has none.
Bytes TextureTga(const Bytes& bytes, const pure3d::Chunk& texture) {
  for (const pure3d::Chunk& image : pure3d::ChildrenOf(bytes, texture)) {
    for (const pure3d::Chunk& data : pure3d::ChildrenOf(bytes, image)) {
      if (data.id != 0x19002 || data.data_size < 16) continue;
      const uint32_t size = pure3d::Le32(&bytes[data.offset + 12]);
      if (size < 18 || 16 + size > data.data_size) continue;
      return Bytes(bytes.begin() + long(data.offset + 16), bytes.begin() + long(data.offset + 16 + size));
    }
  }
  return {};
}
// A face as a sprite of AchBarIcon: a picture element sizes every frame by its
// first, an achievement's picture, so a face must be as large (and is sharper
// on the card for it).
Bytes FaceSprite(std::string_view name, const Bytes& tga) {
  constexpr uint32_t kSide = menu_pictures::kFramedSide;
  uint32_t w = 0, h = 0;
  const Bytes rgba = menu_pictures::TgaToRgba(tga, &w, &h);
  if (rgba.empty()) return {};
  const Bytes large = menu_pictures::Enlarged(w, h, rgba.data(), kSide, kSide);
  return menu_pictures::MakeSprite(name, kSide, kSide, menu_pictures::PaletteTga(kSide, kSide, large.data()));
}
const Portraits& CutPortraits() {
  static Portraits p;
  static bool cut = false;
  if (cut) return p;
  cut = true;
  std::string error;
  Bytes bytes;
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (data_patcher::ReadArchiveFile(kMenusPackage, &bytes, &error) && pure3d::Parse(bytes, &root, &top)) {
    for (const pure3d::Chunk& c : top) {
      const std::string name(pure3d::NameOf(bytes, c));
      if (c.id != pure3d::kChunkSprite || name.rfind(kPortraitPrefix, 0) != 0) continue;
      p.names.push_back(name);
      p.chunks.push_back(pure3d::Copy(bytes, c));
    }
  }
  if (data_patcher::ReadArchiveFile(kMugshotPackage, &bytes, &error) && pure3d::Parse(bytes, &root, &top)) {
    for (const pure3d::Chunk& c : top) {
      const std::string_view name = pure3d::NameOf(bytes, c);
      if (c.id != 0x19000 || (name != kCrashTexture && name != kCocoTexture && name != kDiscTexture)) continue;
      if (const Bytes tga = TextureTga(bytes, c); !tga.empty()) {
        // (the TGA's own size: u16 width / height at 12 / 14)
        const uint32_t w = uint32_t(tga[12] | tga[13] << 8), h = uint32_t(tga[14] | tga[15] << 8);
        if (name == kDiscTexture) {
          p.disc = menu_pictures::MakeSprite(kDiscSprite, w, h, tga);
          continue;
        }
        const bool crash = name == kCrashTexture;
        (crash ? p.crash : p.coco) = FaceSprite(crash ? kCrashSprite : kCocoSprite, tga);
      }
    }
  }
  // The titans' HUD portraits, from whichever package holds each (the first
  // copy of a name wins; only 64 x 64 ones, the size of AchBarIcon's frames).
  const auto started = std::chrono::steady_clock::now();
  data_patcher::ReadArchiveFiles(
      [](std::string_view name) { return name.size() > 4 && name.substr(name.size() - 4) == ".p3d"; },
      [&](std::string_view, const Bytes& file) {
        if (std::search(file.begin(), file.end(), kMugshotPrefix.begin(), kMugshotPrefix.end()) == file.end()) return;
        pure3d::Chunk file_root;
        std::vector<pure3d::Chunk> file_top;
        if (!pure3d::Parse(file, &file_root, &file_top)) return;
        for (const pure3d::Chunk& c : file_top) {
          const std::string_view name = pure3d::NameOf(file, c);
          if (c.id != 0x19000 || name.rfind(kMugshotPrefix, 0) != 0 || name.size() < 5 ||
              name.substr(name.size() - 4) != ".bmp") {
            continue;
          }
          const uint64_t key = NameKey(name);
          if (std::any_of(p.mugshots.begin(), p.mugshots.end(), [&](const auto& m) { return m.key == key; })) continue;
          const Bytes tga = TextureTga(file, c);
          if (tga.empty() || (tga[12] | tga[13] << 8) != 64 || (tga[14] | tga[15] << 8) != 64) continue;
          const std::string sprite = std::string(kMugshotSpritePrefix) + std::string(name);
          if (Bytes face = FaceSprite(sprite, tga); !face.empty()) p.mugshots.push_back({sprite, std::move(face), key});
        }
      });
  REXLOG_INFO("Level-up card: {} mutant portraits, {} titan HUD portraits ({} ms){} from the disc", p.names.size(),
              p.mugshots.size(),
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count(),
              p.crash.empty() ? ", no Crash portrait" : p.coco.empty() ? " and Crash's" : " and Crash's + Coco's");
  return p;
}
// The headings' line (kHeadingLineSprite): the game's HUD meter bar,
// read once from an in-game menus package and made a menu sprite.
const Bytes& HeadingLineSprite() {
  static Bytes sprite;
  static bool cut = false;
  if (cut) return sprite;
  cut = true;
  std::string error;
  Bytes bytes;
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (data_patcher::ReadArchiveFile(kMugshotPackage, &bytes, &error) && pure3d::Parse(bytes, &root, &top)) {
    for (const pure3d::Chunk& c : top) {
      if (c.id != 0x19000 || pure3d::NameOf(bytes, c) != "HUD_Meter_Border_Center.tga") continue;
      if (const Bytes tga = TextureTga(bytes, c); !tga.empty()) {
        const uint32_t w = uint32_t(tga[12] | tga[13] << 8), h = uint32_t(tga[14] | tga[15] << 8);
        sprite = menu_pictures::MakeSprite(kHeadingLineSprite, w, h, tga);
      }
      break;
    }
  }
  if (sprite.empty()) REXLOG_WARN("Options: no HUD meter bar for the headings' lines ({})", error);
  return sprite;
}
std::atomic<int> g_mugshot_first_frame{-1};  // AchBarIcon's frame of the first titan HUD portrait (-1 = none)
std::atomic<int> g_crash_portrait_frame{-1};  // AchBarIcon's frame of Crash's portrait (-1 = none)
std::atomic<int> g_coco_portrait_frame{-1};   // ... of Coco's
std::atomic<bool> g_portraits_added{false};   // AchBarPortrait exists

// THE CARD'S DRAWN GLASS (2026-12-12, a playtest: the game's glass panels
// are 2:1 / 4:1 pictures with a big curved highlight; squeezed onto the 5:1
// card they look odd). A glass of the port's own, DRAWN BY THESE FORMULAS at
// start (no picture file, nothing of the game's): a rounded rectangle at the
// card's own shape, pale aqua and see-through, lighter toward the top, a soft
// wide light band over the upper part, two faint diagonal streaks, and a thin
// white rim with a softer glow inside it, like the game's glass. The texture
// is 512 x 128 (4:1) and the card box 346 x 67 units (5.16:1): it is drawn
// pre-squeezed (in the box's own proportions, sampled kGlassStretch wider) so
// the stretch puts every corner and rim back round and even.
constexpr std::string_view kDrawnGlassSprite = "PortCardGlass.tga";
constexpr int kGlassTexW = 512, kGlassTexH = 128;
constexpr float kGlassStretch = (float(kPopW) / float(kPopH)) / (float(kGlassTexW) / float(kGlassTexH));
Bytes DrawnGlassSprite() {
  const float W = kGlassTexW * kGlassStretch, H = kGlassTexH;  // the drawing's own space (box proportions)
  const float radius = 9.0f;                                     // corners, in texels of height (as the game glass)
  auto smooth = [](float a, float b, float x) {
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
  };
  // 32-bit TGA, rows top to bottom (descriptor 0x28), pixels B G R A.
  Bytes tga(18, 0);
  tga[2] = 2;
  tga[12] = uint8_t(kGlassTexW), tga[13] = uint8_t(kGlassTexW >> 8);
  tga[14] = uint8_t(kGlassTexH), tga[15] = uint8_t(kGlassTexH >> 8);
  tga[16] = 32;
  tga[17] = 0x28;
  for (int ty = 0; ty < kGlassTexH; ++ty) {
    for (int tx = 0; tx < kGlassTexW; ++tx) {
      const float x = (tx + 0.5f) * kGlassStretch, y = ty + 0.5f;
      // Distance to the rounded rectangle's edge (negative inside), in texels.
      const float qx = std::abs(x - W / 2) - (W / 2 - radius), qy = std::abs(y - H / 2) - (H / 2 - radius);
      const float d = std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - radius;
      const float cover = 1 - smooth(-0.8f, 0.8f, d);  // the anti-aliased outline
      // Colours and widths MEASURED off the game's own glass
      // (FE_Common_GlassPanel_Rectangle_Large at its own size, texels of its
      // 128-row height): a faint dark outline 1 texel, a bright rim 3
      // (232, 254, 255), near-white 2 (246, 255, 255): the SAME widths on every
      // side here (on the card the game's picture is stretched 2.6x sideways,
      // so its left / right rims came out thick and its top / bottom thin).
      // Inside: light (228, 248, 246) above a shallow arc (in the game's at
      // y 0.33 of the height in the middle, 0.45 at the sides), then a darker
      // aqua from (190, 238, 234) down to (144, 226, 218); faint diagonal
      // streaks. Solid like the game's (the card's colour makes it 78 % see-through).
      float r = 0, g = 0, b = 0, a = 0;
      if (cover > 0) {
        const float v = y / H, u = x / W;
        auto mix = [](float p, float q, float t) { return p + (q - p) * t; };
        const float arc = 0.33f + 0.12f * (u - 0.5f) * (u - 0.5f) * 4;
        const float upper = 1 - smooth(arc - 0.012f, arc + 0.012f, v);  // (the game's edge: ~2 texels)
        const float down = smooth(arc, 0.78f, v);
        r = mix(mix(190, 144, down), 228, upper);
        g = mix(mix(238, 226, down), 248, upper);
        b = mix(mix(234, 218, down), 246, upper);
        // the streaks: soft diagonal bands toward the light colour
        const float sl = (x - 0.45f * y) / W;
        const float streak = 0.35f * std::exp(-std::pow((sl - 0.22f) / 0.030f, 2.0f)) +
                             0.25f * std::exp(-std::pow((sl - 0.30f) / 0.012f, 2.0f)) +
                             0.20f * std::exp(-std::pow((sl - 0.71f) / 0.025f, 2.0f));
        r = mix(r, 228, streak), g = mix(g, 248, streak), b = mix(b, 246, streak);
        a = 1;
        // the rim, by distance inside the edge (d is negative inside)
        const float in = -d;
        if (in < 1.0f) {
          r = 100, g = 110, b = 110, a = 0.30f;  // faint dark outline
        } else if (in < 4.0f) {
          r = 232, g = 254, b = 255;  // bright rim
        } else if (in < 6.0f) {
          r = 246, g = 255, b = 255;  // near-white inner line
        }
        a *= cover;
      }
      tga.push_back(uint8_t(std::lround(b)));
      tga.push_back(uint8_t(std::lround(g)));
      tga.push_back(uint8_t(std::lround(r)));
      tga.push_back(uint8_t(std::lround(255 * a)));
    }
  }
  return menu_pictures::MakeSprite(kDrawnGlassSprite, kGlassTexW, kGlassTexH, tga);
}

// THE CARD'S GLASS FROM THE GAME'S OWN PICTURE (2026-12-12, "replicate it
// with almost 100% accuracy"): the large glass (kCardGlass, 256 x 128, a
// palettized TGA in every in-game menus package) read from the package being
// patched, i.e. from the player's own disc, and laid out for the card's
// shape. Its EDGE BANDS (rims + corners, kGlassBorder texels) are copied at
// their true size and only the middle is widened: the result is drawn
// pre-squeezed (the box stretches it kGlassStretch sideways), so the left
// and right bands take kGlassBorder / kGlassStretch texels here and come out
// on screen exactly as wide as the top and bottom ones. Sampling is bilinear
// on the source's texel centres. Empty = the picture isn't there (the drawn
// glass above then).
constexpr float kGlassBorder = 12.0f;  // rims (6 texels) + the corners' curve (radius ~9), with room
// `stretch` = how much the box widens the picture (kGlassStretch for the card);
// `name` = the sprite's.
Bytes GlassFromGame(const Bytes& package, std::string_view name = kDrawnGlassSprite, float stretch = kGlassStretch) {
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!pure3d::Parse(package, &root, &top)) return {};
  Bytes tga;
  for (const pure3d::Chunk& c : top) {
    if (c.id == pure3d::kChunkSprite && pure3d::NameOf(package, c) == kCardGlass) tga = TextureTga(package, c);
  }
  // The TGA: type 1 = 8-bit indices + a 256-entry 32-bit B G R A palette.
  if (tga.size() < 18 || tga[2] != 1 || tga[16] != 8 || tga[7] != 32) return {};
  const int sw = tga[12] | tga[13] << 8, sh = tga[14] | tga[15] << 8;
  const size_t map_entries = size_t(tga[5] | tga[6] << 8), id_length = tga[0];
  const size_t palette_at = 18 + id_length, pixels_at = palette_at + 4 * map_entries;
  if (sw <= 2 * kGlassBorder || sh <= 2 * kGlassBorder || tga.size() < pixels_at + size_t(sw) * sh) return {};
  const bool top_down = (tga[17] & 0x20) != 0;
  auto texel = [&](int x, int y, int ch) -> float {  // channel 0 B, 1 G, 2 R, 3 A
    x = std::clamp(x, 0, sw - 1), y = std::clamp(y, 0, sh - 1);
    const int row = top_down ? y : sh - 1 - y;
    const uint8_t index = tga[pixels_at + size_t(row) * sw + x];
    return float(tga[palette_at + 4 * size_t(index) + ch]);
  };
  // Output column -> source x (texel units, continuous).
  const float out_band = kGlassBorder / stretch;  // the side bands here
  auto source_x = [&](float ox) {
    if (ox < out_band) return ox * stretch;
    if (ox > kGlassTexW - out_band) return float(sw) - (kGlassTexW - ox) * stretch;
    const float t = (ox - out_band) / (kGlassTexW - 2 * out_band);
    return kGlassBorder + t * (float(sw) - 2 * kGlassBorder);
  };
  const float ys = float(sh) / kGlassTexH;  // (1 for the 128-row glass)
  Bytes out(18, 0);
  out[2] = 2;
  out[12] = uint8_t(kGlassTexW), out[13] = uint8_t(kGlassTexW >> 8);
  out[14] = uint8_t(kGlassTexH), out[15] = uint8_t(kGlassTexH >> 8);
  out[16] = 32;
  out[17] = 0x28;
  for (int oy = 0; oy < kGlassTexH; ++oy) {
    const float sy = (oy + 0.5f) * ys - 0.5f;
    const int y0 = int(std::floor(sy));
    const float fy = sy - y0;
    for (int ox = 0; ox < kGlassTexW; ++ox) {
      const float sx = source_x(ox + 0.5f) - 0.5f;
      const int x0 = int(std::floor(sx));
      const float fx = sx - x0;
      // Bilinear, colour weighted by alpha (no dark fringe from the
      // transparent corners' black), then alpha.
      float c[4] = {0, 0, 0, 0}, alpha = 0;
      for (int k = 0; k < 4; ++k) {
        const int dx = k & 1, dy = k >> 1;
        const float w = (dx ? fx : 1 - fx) * (dy ? fy : 1 - fy);
        const float a = texel(x0 + dx, y0 + dy, 3) * w;
        for (int ch = 0; ch < 3; ++ch) c[ch] += texel(x0 + dx, y0 + dy, ch) * a;
        alpha += a;
      }
      for (int ch = 0; ch < 3; ++ch) out.push_back(uint8_t(std::lround(alpha > 0 ? c[ch] / alpha : 0)));
      out.push_back(uint8_t(std::lround(alpha)));
    }
  }
  return menu_pictures::MakeSprite(name, kGlassTexW, kGlassTexH, out);
}

// THE MAP SCREEN'S FLAT COLOURS (InGame_Map.pag: the cyan strip behind the
// mission list, the purple title bar and bottom): shapes drawn a little wider
// than a 16:9 screen, so a wider picture showed where they stop. Their left and
// right corners go far out instead: what lies past the picture's edge isn't
// drawn, so 16:9 and 4:3 look as before. (The frame pictures along them:
// ui/menu_frame_wide.h.)
void WidenMapColours(Node& page) {
  constexpr float kMiddle = 320.0f, kReach = 1800.0f;  // canvas units: a picture 7.5 times as wide as tall
  for (Node& layer : page.children) {
    for (Node& e : layer.children) {
      if (e.id != kChunkPolygon) continue;
      // After the name: version, a number, the corner count, x y z each.
      const size_t count_at = pure3d::NameEnd(e) + 8;
      if (e.data.size() < count_at + 4) continue;
      const uint32_t count = e.data[count_at];
      for (uint32_t k = 0; k < count && count_at + 4 + 12 * (k + 1) <= e.data.size(); ++k) {
        float x;
        std::memcpy(&x, &e.data[count_at + 4 + 12 * k], 4);
        x = x < kMiddle ? kMiddle - kReach : kMiddle + kReach;
        uint32_t bits;
        std::memcpy(&bits, &x, 4);
        pure3d::SetNodeLe32(e, count_at + 4 + 12 * k, bits);
      }
    }
  }
}

bool PatchInGameMenus(const Bytes& original, Bytes* patched) {
  Node options, map;
  if (!FindInGamePages(original, &options, &map)) return false;  // another package
  Parts parts;
  std::string error;
  if (!CutInGameParts(options, map, &parts, &error)) {
    REXLOG_WARN("Options: the game's own Options screen stays ({})", error);
    return false;
  }
  // The Brightness guide, from the main menus' package (cut once a run).
  static Node guide;
  static Bytes guide_sprite;
  static bool guide_cut = false;
  if (!guide_cut) {
    guide_cut = true;
    Bytes menus;
    if (!data_patcher::ReadArchiveFile(kMenusPackage, &menus, &error) ||
        !CutGuide(menus, &guide, &guide_sprite)) {
      REXLOG_WARN("Options: no Brightness guide picture in game");
      guide = Node();
      guide_sprite.clear();
    }
  }
  parts.guide = guide;
  std::vector<Bytes> extra;
  if (!guide_sprite.empty()) extra.push_back(guide_sprite);
  if (!HeadingLineSprite().empty()) extra.push_back(HeadingLineSprite());
  for (Bytes& b : AchievementSprites(&parts)) extra.push_back(std::move(b));
  for (Bytes& b : PlayersSprites(&parts)) extra.push_back(std::move(b));
  // The character portraits (only those this package doesn't have already).
  const Portraits& portraits = CutPortraits();
  if (!parts.ach_icons.empty() && !portraits.names.empty()) {
    pure3d::Chunk root;
    std::vector<pure3d::Chunk> top;
    std::vector<std::string> present;
    if (pure3d::Parse(original, &root, &top)) {
      for (const pure3d::Chunk& c : top) {
        if (c.id == pure3d::kChunkSprite) present.emplace_back(pure3d::NameOf(original, c));
      }
    }
    for (size_t i = 0; i < portraits.names.size(); ++i) {
      if (std::find(present.begin(), present.end(), portraits.names[i]) == present.end()) {
        extra.push_back(portraits.chunks[i]);
      }
    }
  }
  if (!parts.ach_icons.empty() && !portraits.crash.empty()) extra.push_back(portraits.crash);
  if (!parts.ach_icons.empty() && !portraits.coco.empty()) extra.push_back(portraits.coco);
  if (!parts.ach_icons.empty() && !portraits.disc.empty()) extra.push_back(portraits.disc);
  {
    // The game's glass laid out for the card (once a run, from the first
    // package that has it); the drawn one if it can't be read.
    static Bytes card_glass;
    if (card_glass.empty()) {
      card_glass = GlassFromGame(original);
      if (!card_glass.empty()) REXLOG_INFO("Message card: glass built from the game's {}", kCardGlass);
    }
    static const Bytes drawn_glass = DrawnGlassSprite();  // (drawn once a run)
    extra.push_back(card_glass.empty() ? drawn_glass : card_glass);
    // ... and for the Achievements list's cards, which are wider.
    static Bytes list_glass;
    constexpr float kListStretch =
        (float(kAchCardW) / float(kAchCardH)) / (float(kGlassTexW) / float(kGlassTexH));
    if (list_glass.empty()) list_glass = GlassFromGame(original, kListGlassSprite, kListStretch);
    if (!list_glass.empty()) {
      extra.push_back(list_glass);
      parts.list_glass = kListGlassSprite;
    } else {
      parts.list_glass = kDrawnGlassSprite;
    }
  }
  if (!parts.ach_icons.empty()) {
    for (const auto& m : portraits.mugshots) extra.push_back(m.chunk);
  }
  // The pause pages that this package has (RebuildProject wants every page
  // it's given; a package without one keeps its pause menu as it was).
  std::vector<std::string_view> pages{kPageName, kMapPageName};
  {
    pure3d::Chunk root;
    std::vector<pure3d::Chunk> top;
    pure3d::Parse(original, &root, &top);
    for (const pure3d::Chunk& c : top) {
      if (c.id != pure3d::kChunkProject || pure3d::NameOf(original, c) != kHostProject) continue;
      for (const pure3d::Chunk& k : pure3d::ChildrenOf(original, c)) {
        if (k.id == pure3d::kChunkPage && pure3d::NameOf(original, k) == "InGame_NV_GlassPanel.pag") {
          Node glass_page = pure3d::ToNode(original, k);
          for (Node& layer : glass_page.children) {  // (2nd layer: BackgroundLayer, GlassPanelLayer)
            if (layer.id != kChunkLayer) continue;
            if (Node* h = Child(layer, kChunkPicture, "Hinge")) parts.ply_hinge = *h;
          }
        }
        for (std::string_view p : kPausePages) {
          if (k.id == pure3d::kChunkPage && pure3d::NameOf(original, k) == p) pages.push_back(p);
        }
        if (k.id == pure3d::kChunkPage && pure3d::NameOf(original, k) == kPauseNoSave2Player) {
          pages.push_back(kPauseNoSave2Player);
        }
        if (!parts.ach_icons.empty() && k.id == pure3d::kChunkPage && pure3d::NameOf(original, k) == kMessageBarPage) {
          pages.push_back(kMessageBarPage);
        }
      }
    }
  }
  const bool ok = RebuildProject(
      original, kHostProject, pages,
      [&](std::string_view name, Node& page) {
        if (name == kMapPageName) {
          WidenMapColours(page);
          return true;
        }
        if (name == kMessageBarPage) {
          Node* layer = Child(page, kChunkLayer);
          if (!layer) return true;
          auto picture = [&](const char* element, const std::vector<std::string>& sprites, int x, int y, int side,
                             uint32_t colour) {
            Node n = parts.arrow;
            pure3d::SetNodeName(n, element);
            if (!(sprites.size() == 1 ? SetPictureSprite(n, sprites[0]) : SetPictureSprites(n, sprites))) return;
            SetBox(n, x, y, side, side);
            pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 29, colour);
            pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 20, kStretchToBox);
            layer->children.push_back(std::move(n));
          };
          // A picture element stretched to its box (the glass is 4:1, the box
          // ~5:1: picture() takes a square side, so the glass is made here).
          {
            Node glass = parts.arrow;
            pure3d::SetNodeName(glass, "AchPopGlass");
            // The port's drawn glass (DrawnGlassSprite: the game's look, the
            // rim even on every side). (A picture element sizes every frame
            // by its first: this 512-wide glass can't share one with the
            // game's 256-wide ones.)
            if (SetPictureSprite(glass, kDrawnGlassSprite)) {
              SetBox(glass, kPopX, kPopY, kPopW, kPopH);
              pure3d::SetNodeLe32(glass, pure3d::NameEnd(glass) + 29, kPopGlassColour);
              pure3d::SetNodeLe32(glass, pure3d::NameEnd(glass) + 20, kStretchToBox);
              layer->children.push_back(std::move(glass));
            }
          }
          {
            // The pocket display's disc behind a level-up's face (drawn
            // first = under it), kDiscScale times the face's box, centred.
            if (!portraits.disc.empty()) {
              const int side = int(std::lround(kBarIconSide * kDiscScale)), d = (side - kBarIconSide) / 2;
              picture("AchBarDisc", {std::string(kDiscSprite)}, kBarIconX - d, kBarIconY - d, side, 0xFFFFFFFF);
            }
            // The achievements' pictures, then Crash's portrait (same size).
            std::vector<std::string> frames = parts.ach_icons;
            if (!portraits.crash.empty()) {
              g_crash_portrait_frame = int(frames.size());
              frames.emplace_back(kCrashSprite);
            }
            if (!portraits.coco.empty()) {
              g_coco_portrait_frame = int(frames.size());
              frames.emplace_back(kCocoSprite);
            }
            // The titans' HUD portraits (MugshotFrame), same size.
            if (!portraits.mugshots.empty()) {
              g_mugshot_first_frame = int(frames.size());
              for (const auto& m : portraits.mugshots) frames.push_back(m.sprite);
            }
            picture("AchBarIcon", frames, kBarIconX, kBarIconY, kBarIconSide, 0xFFFFFFFF);
            // The mutants' portraits: their own element, same box.
            if (!portraits.names.empty()) {
              picture("AchBarPortrait", portraits.names, kBarIconX, kBarIconY, kBarIconSide, 0xFFFFFFFF);
              g_portraits_added = true;
            }
          }
          const int text_x = kBarIconX + kBarIconSide + 9, text_w = kPopX + kPopW - 11 - text_x;
          layer->children.push_back(
              MakeText(parts.label, parts.empty, "AchPopTitle", text_x, kPopY + 36, text_w, kLineHeight, kLeft, kCyan));
          layer->children.push_back(
              MakeText(parts.label, parts.empty, "AchPopName", text_x, kPopY + 8, text_w, kLineHeight, kLeft, kYellow));
          // A game message's counter ("1/13", a voodoo doll pick-up) on the
          // card's right, centred in its height (placed + sized at run time).
          layer->children.push_back(MakeText(parts.label, parts.empty, "AchPopCount", kPopX + kPopW - 11 - 80,
                                             kPopY + (kPopH - kLineHeight) / 2, 80, kLineHeight, kRight, kCyan));
          return true;
        }
        if (name == kPauseNoSave2Player) {
          // Only Drop Out goes; the rest keep the game's spacing from the top.
          Node* layer = Child(page, kChunkLayer);
          Node* menu = layer ? Child(*layer, kChunkMenu, "PauseMenu") : nullptr;
          if (menu && RemoveDropOut(page)) {
            SpacePauseItems(menu->children, 270);  // the page's first item (Resume) sits at y 270
            g_drop_out_removed_no_save = true;
          }
          return true;
        }
        if (name == kPausePages[0] || name == kPausePages[1]) {
          if (!AddPauseAchievements(page)) {
            REXLOG_WARN("Achievements: {} isn't as expected: no Achievements item there", name);
            return true;  // the page as it was: the rest of the patch still counts
          }
          g_pause_patched = true;
          return true;
        }
        Node* layer = Child(page, kChunkLayer);
        if (!layer) return false;
        layer->children = BuildElements(parts);
        return true;
      },
      extra, patched);
  if (ok && !g_patched.exchange(true)) {
    REXLOG_INFO("Options: the port's Options page replaces InGame_Options_XENON in the in-game menus");
  }
  return ok;
}

// ---------------------------------------------------------------------------
// The main menu (package cdd70a8c, GameStart.prj)
// ---------------------------------------------------------------------------
// * GameStart_Start_Xenon.pag: the main menu's list gets "Options" as its
//   third item: a copy of the PS2 main menu's OptionsItem (its text is the
//   game's own translated "Options", GameStart_MainMenu_Options).
// * GameStart_OptionsPS2.pag: the PS2 Options page (unused on the Xbox; the
//   front end's OptionsScreen state 96 shows it) becomes our page, with the
//   glass panel, cogs and hinge of the in-game screen (its own pictures,
//   moved), its menu keeping the name OptionsMenu (the state's track names
//   it) and a title "Options" (the same translated text).
// The row parts come from an in-game menus package (read out of
// default.rcf): the main menu package has every picture but the stars,
// which are copied in.

constexpr std::string_view kMainMenuProject = "GameStart.prj";
constexpr std::string_view kMainMenuPage = "GameStart_Start_Xenon.pag";
constexpr std::string_view kMainMenuPS2Page = "GameStart_Start_PS2.pag";
constexpr std::string_view kMainOptionsPage = "GameStart_OptionsPS2.pag";
constexpr std::string_view kMainOptionsMenu = "OptionsMenu";
constexpr std::string_view kInGamePackage = "package\\7a8185b0.p3d";  // any in-game menus package
// The main menu's items, as the game lays out its four: 50 units apart from
// y 295. Calibration (the original's TV brightness test screen) gives its
// place to Options, its grey scale becomes the Brightness row's guide
// (2026-10-10). "Quit Game" last (2026-10-25, ui/quit_game.h: a PC game
// closes from its own menu; the Xbox had the console's Guide button). Five
// items at the original's 50 units would end at y 95, close to the prompt
// bar: 45 apart keeps the list's top where it was. (An "Achievements" item
// was here for a few days; it lives in the pause menu only now: the
// achievements are earned in play.)
// Six items since "Players" (2026-10-29), 40 apart; since EXTRAS (2026-10-30,
// ui/main_menu_extras.h) two sets of at most five, shown one at a time: 45
// apart again, each set from the top. Six in the first set since PLAY ONLINE
// (2026-12-05): 40 apart, the set centred where the five were.
constexpr int kMainItemStep = 40;
constexpr int kMainItemMiddleY = 205;  // every set centred on it (the five's middle)
constexpr std::string_view kCalibrationItem = "CalibrationItem";

std::atomic<bool> g_main_menu_patched{false};

bool PatchMainMenu(const Bytes& original, Bytes* patched) {
  using pure3d::Chunk;
  // Only the main menu package (the one with GameStart.prj).
  {
    Chunk root;
    std::vector<Chunk> top;
    if (!pure3d::Parse(original, &root, &top)) return false;
    if (std::none_of(top.begin(), top.end(), [&](const Chunk& c) {
          return c.id == pure3d::kChunkProject && pure3d::NameOf(original, c) == kMainMenuProject;
        })) {
      return false;
    }
  }
  auto fail = [](const std::string& why) {
    REXLOG_WARN("Options: no Options in the main menu ({})", why);
    return false;
  };
  // The row parts and the star pictures, from an in-game menus package.
  Bytes ingame;
  std::string error;
  if (!data_patcher::ReadArchiveFile(kInGamePackage, &ingame, &error)) return fail(error);
  Node options, map;
  if (!FindInGamePages(ingame, &options, &map)) return fail("the in-game menus aren't as expected");
  Parts parts;
  if (!CutInGameParts(options, map, &parts, &error)) return fail(error);
  std::vector<Bytes> stars;
  {
    Chunk root;
    std::vector<Chunk> top;
    pure3d::Parse(ingame, &root, &top);
    for (const Chunk& c : top) {
      const std::string_view name = pure3d::NameOf(ingame, c);
      if (c.id == pure3d::kChunkSprite && (name == "FE_star_open.tga" || name == "FE_star_closed.tga")) {
        stars.push_back(pure3d::Copy(ingame, c));
      }
    }
  }
  if (stars.size() != 2) return fail("no star pictures");

  // From the main menu package itself: the PS2 main menu's Options item, and
  // the pictures + a "_Empty" of the PS2 Options page (its texts use the
  // menus' own text bank, which is loaded here; the in-game one isn't).
  Node ps2_item;
  {
    Chunk root;
    std::vector<Chunk> top;
    pure3d::Parse(original, &root, &top);
    for (const Chunk& c : top) {
      if (c.id != pure3d::kChunkProject || pure3d::NameOf(original, c) != kMainMenuProject) continue;
      for (const Chunk& k : pure3d::ChildrenOf(original, c)) {
        if (k.id != pure3d::kChunkPage || pure3d::NameOf(original, k) != kMainMenuPS2Page) continue;
        Node page = pure3d::ToNode(original, k);
        if (Node* layer = Child(page, kChunkLayer)) {
          if (Node* menu = Child(*layer, kChunkMenu)) {
            if (Node* item = Child(*menu, kChunkItem, "OptionsItem")) ps2_item = *item;
          }
        }
      }
    }
  }
  if (ps2_item.id != kChunkItem) return fail("no PS2 Options item");
  Node main_guide;
  Bytes unused_sprite;  // already in this package
  CutGuide(original, &main_guide, &unused_sprite);
  // The Achievements screen's pictures (achievements.h MenuSprites).
  if (!HeadingLineSprite().empty()) stars.push_back(HeadingLineSprite());
  for (Bytes& b : AchievementSprites(&parts)) stars.push_back(std::move(b));
  parts.list_glass = kCardGlass;  // (the list isn't reached from the main menu)
  for (Bytes& b : PlayersSprites(&parts)) stars.push_back(std::move(b));

  const bool ok = RebuildProject(
      original, kMainMenuProject, {kMainMenuPage, kMainOptionsPage},
      [&](std::string_view name, Node& page) {
        Node* layer = Child(page, kChunkLayer);
        if (!layer) return false;
        if (name == kMainMenuPage) {
          Node* menu = Child(*layer, kChunkMenu);
          if (!menu || menu->children.size() != 4) return false;  // the original's four
          auto& items = menu->children;
          const auto calibration = std::find_if(items.begin(), items.end(), [](const Node& n) {
            return pure3d::NodeName(n) == kCalibrationItem;
          });
          if (calibration == items.end()) return false;
          items.erase(calibration);
          items.insert(items.begin() + 2, ps2_item);  // New, Load, Options, Credits (Online goes in below)
          // The order (options_page.h): New Game, Load Game, PLAY ONLINE,
          // Options, EXTRAS, QUIT GAME | PLAYERS, Credits | HOST GAME, JOIN
          // GAME, (third online item). The new items are copies of Options' (Play Online, Extras,
          // Players, Host, Join) or Credits' (Quit) item, renamed (siblings
          // keep unique names); their words go in at run time
          // (achievements_screen.cpp, quit_game.cpp, main_menu_extras.cpp,
          // net/online_menu.cpp: the menus' text bank has none of these).
          if (items.size() != 4) return false;  // New, Load, Options, Credits
          const Node credits = items[3];
          items.pop_back();
          auto make = [&](const Node& from, const char* item_name, const char* text_name, Node* out) {
            *out = from;
            pure3d::SetNodeName(*out, item_name);
            if (out->children.empty() || out->children[0].children.empty()) return false;
            pure3d::SetNodeName(out->children[0].children[0], text_name);
            return true;
          };
          Node online, extras, quit, players, host, join, third, fourth;
          if (!make(ps2_item, "OnlineItem", "OnlineItemText", &online) ||
              !make(ps2_item, "ExtrasItem", "ExtrasItemText", &extras) ||
              !make(credits, "QuitItem", "QuitItemText", &quit) ||
              !make(ps2_item, "PlayersItem", "PlayersItemText", &players) ||
              !make(ps2_item, "HostItem", "HostItemText", &host) ||
              !make(ps2_item, "JoinItem", "JoinItemText", &join) ||
              !make(ps2_item, "OnlineThirdItem", "OnlineThirdItemText", &third) ||
              !make(ps2_item, "OnlineFourthItem", "OnlineFourthItemText", &fourth)) {
            return false;
          }
          items.insert(items.begin() + kMainMenuOnlineItem, online);  // New, Load, Online, Options
          items.push_back(extras);
          items.push_back(quit);
          items.push_back(players);
          items.push_back(credits);
          items.push_back(host);
          items.push_back(join);
          items.push_back(third);
          items.push_back(fourth);  // Network: Steam / Direct IP (net/online_menu.h)
          if (int(items.size()) != kMainMenuItemCount) return false;
          // Evenly apart (each item's text: look -> text), each set CENTRED on
          // the same middle (y 205).
          for (size_t i = 0; i < menu->children.size(); ++i) {
            Node& item = menu->children[i];
            if (item.children.empty() || item.children[0].children.empty()) return false;
            Node& text = item.children[0].children[0];
            const size_t e = pure3d::NameEnd(text);
            const int set = MainMenuSetOf(int(i));
            const int row = int(i) - kMainMenuSetFirst[set];
            const int count = kMainMenuSetSize[set];
            const int y = kMainItemMiddleY + kMainItemStep * (count - 1) / 2 - kMainItemStep * row;
            SetBox(text, int(pure3d::NodeLe32(text, e + 4)), y,
                   int(pure3d::NodeLe32(text, e + 12)), int(pure3d::NodeLe32(text, e + 16)));
          }
          return true;
        }
        // The PS2 Options page -> ours.
        Node* panel = Child(*layer, kChunkPicture, "OptionsMenu_Panel");
        Node* cog = Child(*layer, kChunkPicture, "cog1");
        Node* hinge = Child(*layer, kChunkPicture, "OptionsMenu_PanelHinge");
        Node* menu = Child(*layer, kChunkMenu, kMainOptionsMenu);
        if (!panel || !cog || !hinge || !menu || menu->children.empty()) return false;
        // A "_Empty" of the menus' bank: the Sound row's third value.
        Node* sound = Child(*menu, kChunkItem, "SoundMenu");
        if (!sound || sound->children.size() < 2 || sound->children[1].children.empty() ||
            sound->children[1].children[0].children.size() < 3) {
          return false;
        }
        Parts p = parts;
        p.guide = main_guide;
        p.empty = sound->children[1].children[0].children[2];
        // The menu keeps the page's own header (its name: the track finds it).
        p.menu = *menu;
        p.menu.children.clear();
        // The title: the in-game title's place, the translated "Options".
        p.title.children = {ps2_item.children[0].children[0].children[0]};
        pure3d::SetNodeName(p.title, "OptTitle");
        // The in-game screen's glass panel page, rebuilt from this page's own
        // pictures (InGame_NV_GlassPanel: panel 500 x 354 at (70, 34), 78 %
        // opaque; cogs at (98, 448) and (39, 395); hinge at (57, 310)).
        // All moved left by kShift, as options_menu.cpp moves the in-game
        // page (the card stands on the right).
        Node glass = *panel;
        SetBox(glass, 70 + kShift, 34, 500, 354);
        pure3d::SetNodeLe32(glass, pure3d::NameEnd(glass) + 29, kGlassColour);
        Node cog_a = *cog, cog_b = *cog;
        // cog_a keeps the PS2 page's name "cog1": the screen's slide-in
        // (options_menu.cpp, the game's own code) turns it, found by that
        // name; the panel and hinge keep theirs too, and the layer its
        // "OptionsMenu" (the slide moves the layer).
        pure3d::SetNodeName(cog_a, "cog1");
        pure3d::SetNodeName(cog_b, "OptCog2");
        SetBox(cog_a, 98 + kShift, 448, 90, 90);
        SetBox(cog_b, 39 + kShift, 395, 90, 90);
        p.ply_hinge = *hinge;
        Node hinge_copy = *hinge;
        SetBox(hinge_copy, 57 + kShift, 310, 100, 150);
        p.backdrop = {glass, cog_a, cog_b, hinge_copy};
        layer->children = BuildElements(p);
        return true;
      },
      stars, patched);
  if (!ok) return fail("the main menu pages aren't as expected");
  if (!g_main_menu_patched.exchange(true)) {
    REXLOG_INFO("Options: \"Options\" added to the main menu (its page replaces GameStart_OptionsPS2)");
  }
  return true;
}

// ---------------------------------------------------------------------------
// THE SELECTED ROW PULSES ("jumps"), like every selected item in the game
// ---------------------------------------------------------------------------
// The pulse is the menu's own update (Scrooby Menu vtable slot 5,
// sub_8237A070: the selected item's label and value scaled by a sine of a
// timer at menu +148), which CMenuAction's Update (sub_820D2A00, at
// 0x820D2A44) calls only when byte +41 of its FEMenu TRACK is set. That
// comes from the FEMenu item in the state's action list in Frontend.bfig
// (type 0x7B641ABE: u32, f32, three strings (screen, page, menu: u32
// length + bytes padded to 4), then four u32): the THIRD u32 is 1 in the
// pause menu's and the main menu's items (their selections pulse) and 0 in
// the in-game Options' Xbox branch (node 958) and the main menu's
// OptionsScreen (96): the original Options rows never pulsed. Both set to 1
// (read 2026-10-11; first tried: adding an FEMenuCursor track as the pause
// states have, but its CMenuCursorAction (vtable 0x82023B4C) does nothing on
// the Xbox: Enter = Update = sub_820E77F0, "return 1").
constexpr uint32_t kTrackMenu = 0x7B641ABE;
constexpr size_t kMenuItemPulseField = 2;  // of the four u32 after the strings
struct PulseFor {
  int node;
  std::string_view node_name;
};
constexpr PulseFor kPulses[] = {{958, "ContentXenon"}, {96, "OptionsScreen"}};
std::atomic<bool> g_pulse_patched{false};

uint32_t Be32At(const Bytes& b, size_t p) {
  return uint32_t(b[p]) << 24 | uint32_t(b[p + 1]) << 16 | uint32_t(b[p + 2]) << 8 | b[p + 3];
}

bool PatchMenuPulse(const Bytes& original, Bytes* patched) {
  fight_tree::Tree tree;
  if (!tree.Load(original)) return false;
  for (const PulseFor& n : kPulses) {
    if (n.node > tree.Count() || tree.NameOf(n.node) != n.node_name) {
      REXLOG_WARN("Options: the selection doesn't pulse (node {} isn't {})", n.node, n.node_name);
      return false;
    }
    Bytes record = tree.Record(n.node);
    size_t p = 8;
    while (p + 4 <= record.size() && Be32At(record, p) != kTrackMenu) p += 4;
    if (p + 12 > record.size()) return false;
    p += 12;  // type, u32, f32
    for (int str = 0; str < 3 && p + 4 <= record.size(); ++str) {
      p += 4 + ((size_t(Be32At(record, p)) + 3) & ~size_t(3));
    }
    const size_t field = p + 4 * kMenuItemPulseField;
    if (field + 4 > record.size()) return false;
    record[field] = record[field + 1] = record[field + 2] = 0;
    record[field + 3] = 1;
    tree.Replace(n.node, record);
  }
  *patched = tree.Save();
  if (!g_pulse_patched.exchange(true)) {
    REXLOG_INFO("Options: the selected row pulses (FEMenu tracks of front end nodes 958 and 96)");
  }
  return true;
}


}  // namespace

void Register() {
  data_patcher::Register("options page", data_patcher::kCategoryFrontend, "", PatchInGameMenus);
  data_patcher::Register("options selection pulse", data_patcher::kCategoryFightTree, "Frontend",
                         PatchMenuPulse);
  data_patcher::Register("main menu options", data_patcher::kCategoryFrontend, "cdd70a8c",
                         PatchMainMenu);
}

bool Available() { return g_patched.load(); }
bool MainMenuAvailable() { return g_main_menu_patched.load(); }
bool PauseAchievementsAvailable() { return g_pause_patched.load(); }
bool PauseDropOutRemoved() { return g_drop_out_removed.load(); }
bool PauseNoSaveDropOutRemoved() { return g_drop_out_removed_no_save.load(); }
bool PlayersCardsAvailable() { return g_players_cards.load(); }
int CrashPortraitFrame() { return g_crash_portrait_frame.load(); }
int CocoPortraitFrame() { return g_coco_portrait_frame.load(); }
int MugshotFrame(uint64_t key) {
  const int first = g_mugshot_first_frame.load();
  if (first < 0 || !key) return -1;
  const Portraits& p = CutPortraits();
  for (size_t i = 0; i < p.mugshots.size(); ++i) {
    if (p.mugshots[i].key == key) return first + int(i);
  }
  return -1;
}
int PortraitFrame(std::string_view sprite) {
  if (!g_portraits_added.load()) return -1;
  const Portraits& p = CutPortraits();
  for (size_t i = 0; i < p.names.size(); ++i) {
    if (p.names[i].size() == sprite.size() &&
        std::equal(sprite.begin(), sprite.end(), p.names[i].begin(),
                   [](char a, char b) { return std::tolower(uint8_t(a)) == std::tolower(uint8_t(b)); })) {
      return int(i);
    }
  }
  return -1;
}

}  // namespace options_page
