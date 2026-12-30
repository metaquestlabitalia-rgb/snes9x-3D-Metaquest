#include "menu.h"

#include <cstring>
#include <unordered_map>

#include "emu.h"
#include "input.h"
#include "var8x10font.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace menu {
namespace {

constexpr int kFontWidth = 8;
constexpr int kFontHeight = 10;

// The options pages are drawn at four times the font's own size and the
// browsers at twice, so a long file name still fits across the panel while the
// options stay comfortable to read.
constexpr int kOptionScale = 4;
constexpr int kRomScale = 2;

constexpr int kMarginX = 64;
constexpr int kTitleY = 48;
constexpr int kDividerY = 108;

constexpr int kOptionFirstRow = 132;
constexpr int kOptionRowHeight = 60;

constexpr int kRomFirstRow = 128;
constexpr int kRomRowHeight = 34;

constexpr int kControlRowHeight = 52;
constexpr int kControlScale = 3;

// RGB565.
constexpr uint16_t kPanel     = 0x18E3;
constexpr uint16_t kBorder    = 0x5AEB;
constexpr uint16_t kText      = 0xFFFF;
constexpr uint16_t kDimText   = 0xAD55;
constexpr uint16_t kHighlight = 0x02BF;
constexpr uint16_t kTitle     = 0xFD20;

// The main page holds what you reach for while playing. Anything set once and
// left alone lives a level down, so the list stays short enough to read.
enum Item { kLoadRom, kSlot, kSaveState, kLoadState, kControls, kSettings,
            kGameLook, kCommonLook, kRecenter, kUpdate, kDownloadPage, kCloseItem,
            kItemCount };

enum SettingItem { kSaveLook, kAutoLook, kRedoAutoLook, kDistance, kWidth, kStereo, kDepthMode, kSmoothing,
                   kLineParallax, kSpriteVolume, kUpscale, kScreenEffect, kScanWidth, kScanDark, kCrtMask, kDepthBlur, kEdgeFade,
                   kPassthrough, kGamma,
                   kCrossfeed, kSoundChip, kSoundFilter, kDisplayRate, kResolution, kRomFolder, kStorage, kLanguage, kResetDefaults, kSettingsBack, kSettingCount };

enum class Page { Options, Settings, Controls, Pad, Roms, Folders };

bool g_open = false;
bool g_dirty = true;
Page g_page = Page::Options;

int g_selected = 0;
int g_setting_selected = 0;
int g_setting_scroll = 0;
int g_control_selected = 0;
int g_pad_selected = 0;
int g_slot = 0;
float g_message_timer = 0.0f;

std::string g_rom_dir;
bool g_storage_access = false;

std::string g_folder;
std::string g_chosen_folder;
std::vector<std::string> g_subfolders;
int g_folder_selected = 0;
int g_folder_scroll = 0;

std::vector<std::string> g_roms;
std::string g_chosen_rom;
int g_rom_selected = 0;
int g_rom_scroll = 0;

float g_last_radius = -1.0f;
float g_last_angle = -1.0f;
float g_last_stereo = -1.0f;
float g_last_gamma = -1.0f;
int g_last_split = -1;
int g_last_filter = -1;
int g_last_effects = -1;
int g_game_look = 0;
bool g_passthrough_available = false;
bool g_mode_held = false;
bool g_mode_was_held = false;

// The effect settings folded into one number, to notice when any changes.
int EffectsKey(const vr::ScreenGeometry &screen)
{
	return screen.upscale + screen.screen_effect * 2 + screen.depth_blur * 8 +
	       screen.edge_fade * 32 + (screen.passthrough ? 256 : 0) +
	       screen.sprite_volume * 512 + (screen.line_parallax ? 2048 : 0) +
	       screen.display_rate * 4096 + screen.resolution * 16384 +
	       (screen.auto_look ? 65536 : 0) + screen.scan_width * 131072 +
	       screen.scan_dark * 524288 + screen.crt_mask * 2097152 +
	       screen.crossfeed * 8388608 + screen.sound_chip * 16777216 + (screen.sound_filter ? 67108864 : 0);
}

// --- language ------------------------------------------------------------------
//
// Everything is written in English; with Italian chosen, each piece of text
// is looked up just before it is measured or drawn.  The table is in UTF-8
// for reading and turned into the font's Latin-1 once.

int g_language = 0;   // 0 English, 1 Italian

std::string ToLatin1(const char *utf8)
{
	std::string out;
	for (const unsigned char *p = reinterpret_cast<const unsigned char *>(utf8); *p; p++)
	{
		if (*p < 0x80)
			out += static_cast<char>(*p);
		else if ((*p & 0xE0) == 0xC0 && p[1])
		{
			out += static_cast<char>(((*p & 0x1F) << 6) | (p[1] & 0x3F));
			p++;
		}
	}
	return out;
}

const std::unordered_map<std::string, std::string> &ItalianTable()
{
	static const std::unordered_map<std::string, std::string> table = [] {
		const char *pairs[][2] = {
			// Main page
			{"VR OPTIONS", "OPZIONI VR"},
			{"Load ROM...", "Carica ROM..."},
			{"Save slot", "Slot salvataggio"},
			{"Save game", "Salva partita"},
			{"Load game", "Carica partita"},
			{"Controls...", "Comandi..."},
			{"Settings...", "Impostazioni..."},
			{"Save look for this game", "Salva look per questo gioco"},
			{"Use common look", "Usa look comune"},
			{"Recenter screen", "Ricentra schermo"},
			{"Update", "Aggiorna"},
			{"Download page", "Pagina download"},
			{"Close", "Chiudi"},
			{"in use", "in uso"},
			{"saved", "salvato"},
			{"no game", "nessun gioco"},
			{"browser", "browser"},
			{"checking", "controllo..."},
			{"up to date", "aggiornata"},
			{"new! get it", "nuova! prendila"},
			{"press Install", "premi Installa"},
			{"offline", "offline"},
			{"failed, retry", "errore, riprova"},
			{"allow, retry", "consenti, riprova"},
			{"  (empty)", "  (vuoto)"},
			{"  (used)", "  (usato)"},
			// Settings
			{"SETTINGS", "IMPOSTAZIONI"},
			{"Auto look (from demo)", "Look automatico (demo)"},
			{"3D comfort (distance)", "Comfort 3D (distanza)"},
			{"Screen size", "Grandezza schermo"},
			{"Stereo depth", "Profondità stereo"},
			{"Depth mode", "Tipo di profondità"},
			{"Layers", "Strati"},
			{"Warp", "Deformazione"},
			{"Smoothing", "Ammorbidimento"},
			{"Pixels", "Pixel"},
			{"Sharp", "Nitido"},
			{"Smooth", "Morbido"},
			{"Softer", "Più morbido"},
			{"Line parallax", "Parallasse righe"},
			{"Sprite volume", "Volume sprite"},
			{"Pixel art filter", "Filtro pixel art"},
			{"Screen effect", "Effetto schermo"},
			{"Scanlines", "Scanline"},
			{"  Scanline width", "  Spessore scanline"},
			{"  Scanline darkness", "  Scurezza scanline"},
			{"  CRT mask", "  Maschera CRT"},
			{"Thin", "Sottile"},
			{"Thinner", "Più sottile"},
			{"Hairline", "Finissima"},
			{"Normal", "Normale"},
			{"Light", "Leggera"},
			{"Medium", "Media"},
			{"Strong", "Forte"},
			{"Soft", "Morbida"},
			{"High", "Alta"},
			{"Low", "Bassa"},
			{"Depth blur", "Sfocatura profondità"},
			{"Edge fade", "Bordi sfumati"},
			{"Room around", "Stanza attorno"},
			{"Display rate", "Frequenza schermo"},
			{"Resolution", "Risoluzione"},
			{"ROM folder...", "Cartella ROM..."},
			{"Storage access", "Accesso ai file"},
			{"granted", "concesso"},
			{"not granted", "non concesso"},
			{"not available", "non disponibile"},
			{"Language", "Lingua"},
			{"save changes", "salva modifiche"},
			{"Redo auto look now", "Rifai look automatico ora"},
			{"Look saved for this game", "Look salvato per questo gioco"},
			{"Auto look: the demo showed too little", "Look automatico: la demo mostra troppo poco"},
			{"Xbox pad...", "Pad Xbox..."},
			{"XBOX PAD", "PAD XBOX"},
			{"D-pad and left stick steer; LT/RT save and load.",
			 "Croce e stick sinistro muovono; LT/RT salvano e caricano."},
			{"A (bottom)", "A (in basso)"},
			{"B (right)", "B (a destra)"},
			{"X (left)", "X (a sinistra)"},
			{"Y (top)", "Y (in alto)"},
			{"Headphone crossfeed", "Crossfeed cuffie"},
			{"Sound chip", "Chip audio"},
			{"Model 1", "Modello 1"},
			{"Model 2", "Modello 2"},
			{"Clean", "Pulito"},
			{"Sound filter", "Filtro audio"},
			{"Sound interpolation", "Interpolazione audio"},
			{"Original", "Originale"},
			{"Sharpest", "Il più nitido"},
			{"Reset to defaults", "Ripristina predefiniti"},
			{"< Back", "< Indietro"},
			{"on", "sì"},
			{"off", "no"},
			{"none", "nessuno"},
			{"more ^", "altro ^"},
			{"more v", "altro v"},
			{"more ^v", "altro ^v"},
			// ROM list, folders, controls
			{"LOAD ROM", "CARICA ROM"},
			{"ROM FOLDER", "CARTELLA ROM"},
			{"No ROMs in this folder", "Nessuna ROM in questa cartella"},
			{"[ Use this folder ]", "[ Usa questa cartella ]"},
			{"Use this folder", "Usa questa cartella"},
			{"CONTROLS", "COMANDI"},
			{"Left stick is always the d-pad.", "Lo stick sinistro è sempre la croce."},
			{"Up", "Su"},
			{"Down", "Giù"},
			{"Left", "Sinistra"},
			{"Right", "Destra"},
			{"D-pad", "Croce"},
			{"Left trigger", "Grilletto sinistro"},
			{"Right trigger", "Grilletto destro"},
			{"Left grip", "Grip sinistro"},
			{"Right grip", "Grip destro"},
			{"Right stick", "Stick destro"},
			{"Stick: move/change   A: select   Grip: grab",
			 "Stick: muovi/cambia   A: scegli   Grip: afferra"},
			// Notices
			{"Update ready: see the menu", "Aggiornamento pronto: vedi il menu"},
			{"Checksum corrected for this ROM", "Checksum corretto per questa ROM"},
			{"STUDYING THE DEMO", "STUDIO LA DEMO"},
		};
		std::unordered_map<std::string, std::string> map;
		for (const auto &pair : pairs)
			map[pair[0]] = ToLatin1(pair[1]);
		return map;
	}();
	return table;
}

// The words of the line parallax summary, in the order they are replaced.
const char *kSummaryWords[][2] = {
	{"few layers", "pochi piani"},
	{"many layers", "molti piani"},
	{", parallax bands", ", bande di parallasse"},
	{", big sprites", ", sprite grandi"},
	{", small sprites", ", sprite piccoli"},
	{", sprites", ", sprite"},
	{" backgrounds", " sfondi"},
	{" background", " sfondo"},
};

std::string ReplaceAll(std::string text, const std::string &from, const std::string &to)
{
	for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
		text.replace(at, from.size(), to);
	return text;
}

// Text whose start is fixed and whose end is a name or a number.
struct Prefix { const char *english; const char *italian; };
constexpr Prefix kPrefixes[] = {
	{"Saved to slot ", "Salvato nello slot "},
	{"Loaded slot ", "Caricato lo slot "},
	{"Could not save slot ", "Impossibile salvare lo slot "},
	{"Could not load slot ", "Impossibile caricare lo slot "},
	{"Could not load ", "Impossibile caricare "},
	{"Loaded ", "Caricato "},
	{"loading ", "scarico "},
};

std::string Tr(const std::string &text)
{
	if (g_language != 1 || text.empty())
		return text;

	const auto &table = ItalianTable();
	const auto found = table.find(text);
	if (found != table.end())
		return found->second;

	// "0  (empty)": a slot number in front.
	if (text.find("(empty)") != std::string::npos)
		return ReplaceAll(text, "(empty)", "(vuoto)");
	if (text.find("(used)") != std::string::npos)
		return ReplaceAll(text, "(used)", "(usato)");

	// "Slot 3 is empty"
	if (text.rfind("Slot ", 0) == 0 && text.size() > 9 &&
	    text.compare(text.size() - 9, 9, " is empty") == 0)
		return text.substr(0, text.size() - 9) + " vuoto";

	if (text.rfind("Auto look: ", 0) == 0 && text != "Auto look: the demo showed too little")
	{
		std::string summary = text.substr(11);
		for (const auto &word : kSummaryWords)
			summary = ReplaceAll(summary, word[0], word[1]);
		return "Look automatico: " + summary;
	}

	for (const Prefix &prefix : kPrefixes)
	{
		const size_t length = strlen(prefix.english);
		if (text.compare(0, length, prefix.english) == 0)
			return prefix.italian + text.substr(length);
	}
	return text;
}

// For words whose Italian depends on what they describe ("Low" sprites but
// "Low" resolution, and so on).
std::string TrValue(const std::string &label, const std::string &value)
{
	if (g_language == 1)
	{
		if (label == "Sound filter" && value == "Soft")
			return "Morbido";
		if (label == "Sprite volume")
		{
			if (value == "Low") return "Basso";
			if (value == "Medium") return "Medio";
			if (value == "High") return "Alto";
		}
	}
	return Tr(value);
}

// --- text -------------------------------------------------------------------

// The font has no accented letters, so the few Italian needs are drawn as
// the plain letter with a stroke above it (Latin-1 codes).
struct Accented { uint8_t code; char base; bool acute; };
constexpr Accented kAccented[] = {
	{0xE0, 'a', false}, {0xE8, 'e', false}, {0xE9, 'e', true},
	{0xEC, 'i', false}, {0xF2, 'o', false}, {0xF9, 'u', false},
};

const Accented *FindAccented(uint8_t c)
{
	for (const Accented &accented : kAccented)
		if (accented.code == c)
			return &accented;
	return nullptr;
}

int GlyphWidth(uint8_t c)
{
	if (const Accented *accented = FindAccented(c))
		c = static_cast<uint8_t>(accented->base);
	if (c < 32)
		return kFontWidth;
	return kFontWidth - var8x10font_kern[c - 32][0] - var8x10font_kern[c - 32][1];
}

int TextWidth(const std::string &english, int scale)
{
	const std::string text = Tr(english);
	int width = 0;
	for (unsigned char c : text)
		width += (GlyphWidth(c) - 1) * scale;
	return width;
}

void FillRect(uint16_t *pixels, int stride, int height,
              int x0, int y0, int w, int h, uint16_t colour)
{
	for (int y = std::max(0, y0); y < std::min(height, y0 + h); y++)
		for (int x = std::max(0, x0); x < std::min(stride, x0 + w); x++)
			pixels[y * stride + x] = colour;
}

int DrawChar(uint16_t *pixels, int stride, int height, int x, int y,
             uint8_t c, uint16_t colour, int scale)
{
	if (c < 32)
		return 0;

	const Accented *accented = FindAccented(c);
	if (accented)
		c = static_cast<uint8_t>(accented->base);

	const int index = c - 32;
	const int width = GlyphWidth(c);
	const int line = (index >> 4) * kFontHeight;
	const int offset = (index & 15) * kFontWidth + var8x10font_kern[index][0];

	// An accented i loses its dot, which is where the accent goes.
	const int first_row = accented && accented->base == 'i' ? 3 : 0;
	for (int row = first_row; row < kFontHeight; row++)
		for (int column = 0; column < width; column++)
			if (var8x10font[line + row][offset + column] == '#')
				FillRect(pixels, stride, height,
				         x + column * scale, y + row * scale, scale, scale, colour);

	if (accented)
	{
		// Two pixels on the slant, over the middle of the letter.
		const int middle = (accented->base == 'i' ? 2 : 3) - var8x10font_kern[index][0];
		const int top = accented->acute ? middle : middle - 1;
		const int bottom = accented->acute ? middle - 1 : middle;
		FillRect(pixels, stride, height, x + top * scale, y, scale, scale, colour);
		FillRect(pixels, stride, height, x + bottom * scale, y + scale, scale, scale, colour);
	}

	return (width - 1) * scale;
}

void DrawText(uint16_t *pixels, int stride, int height, int x, int y,
              const std::string &english, uint16_t colour, int scale)
{
	const std::string text = Tr(english);
	for (unsigned char c : text)
		x += DrawChar(pixels, stride, height, x, y, c, colour, scale);
}

// Shortens from the middle, keeping both ends. ROM names differ in their
// region and revision suffixes as often as in their titles, and a path's last
// component is the part worth reading, so cutting the end off either would
// throw away what identifies it.
std::string Elide(const std::string &english, int available, int scale)
{
	const std::string text = Tr(english);
	if (TextWidth(text, scale) <= available)
		return text;

	const int ellipsis = TextWidth("...", scale);
	if (available <= ellipsis)
		return "...";

	const int tail_budget = (available - ellipsis) * 2 / 5;

	size_t tail = 0;
	while (tail < text.size() &&
	       TextWidth(text.substr(text.size() - tail - 1), scale) <= tail_budget)
		tail++;

	const int head_budget =
		available - ellipsis - TextWidth(text.substr(text.size() - tail), scale);

	size_t head = 0;
	while (head + tail < text.size() &&
	       TextWidth(text.substr(0, head + 1), scale) <= head_budget)
		head++;

	return text.substr(0, head) + "..." + text.substr(text.size() - tail);
}

std::string Format(const char *format, float value)
{
	char buffer[64];
	snprintf(buffer, sizeof(buffer), format, value);
	return buffer;
}

// One row of a label with an optional value on the right, shortened so a long
// value cannot run back over its label.
void DrawRow(uint16_t *pixels, int width, int height, int y, bool selected,
             const std::string &label, const std::string &value, int scale)
{
	if (selected)
		FillRect(pixels, width, height, kMarginX - 24, y - 12,
		         width - 2 * (kMarginX - 24), kFontHeight * scale + 24, kHighlight);

	DrawText(pixels, width, height, kMarginX, y, label,
	         selected ? kText : kDimText, scale);

	if (value.empty())
		return;

	const int room = width - 2 * kMarginX - TextWidth(label, scale) - 3 * scale;
	const std::string shown = Elide(TrValue(label, value), room, scale);

	DrawText(pixels, width, height, width - kMarginX - TextWidth(shown, scale), y,
	         shown, selected ? kText : kDimText, scale);
}

// This build's number, from the updater.
int g_update_current = 0;

void DrawHeader(uint16_t *pixels, int width, int height, const char *title)
{
	DrawText(pixels, width, height, kMarginX, kTitleY, title, kTitle, kOptionScale);

	std::string version = std::string("Mega Drive 3D ") + MD3D_VERSION;
	if (g_update_current > 0)
		version += " build " + std::to_string(g_update_current);
	DrawText(pixels, width, height,
	         width - kMarginX - TextWidth(version, kRomScale), kTitleY + 6,
	         version, kDimText, kRomScale);

	const std::string credit = "Genesis Plus GX core, Snes9x 3D frontend";
	DrawText(pixels, width, height,
	         width - kMarginX - TextWidth(credit, kRomScale), kTitleY + 28,
	         credit, kDimText, kRomScale);

	FillRect(pixels, width, height, kMarginX, kDividerY, width - 2 * kMarginX, 2,
	         kBorder);
}

int VisibleRomRows(int height)
{
	return std::max(1, (height - kRomFirstRow - 70) / kRomRowHeight);
}

// --- main page ---------------------------------------------------------------

// --- the app's own updates -------------------------------------------------------

int g_update_state = 0;
int g_update_latest = 0;
int g_update_progress = 0;

// The same numbers as updater::State.
enum UpdateState { kUpIdle, kUpChecking, kUpToDate, kUpAvailable, kUpDownloading,
                   kUpWaiting, kUpCheckFailed, kUpInstallFailed, kUpNeedsPermission };

std::string UpdateValue()
{
	switch (g_update_state)
	{
		case kUpChecking:        return "checking";
		case kUpToDate:          return "up to date";
		case kUpAvailable:       return "new! get it";
		case kUpDownloading:     return "loading " + std::to_string(g_update_progress) + "%";
		case kUpWaiting:         return "press Install";
		case kUpCheckFailed:     return "offline";
		case kUpInstallFailed:   return "failed, retry";
		case kUpNeedsPermission: return "allow, retry";
		default:                 return "";
	}
}

const char *LabelText(int item)
{
	switch (item)
	{
		case kLoadRom:   return "Load ROM...";
		case kSlot:      return "Save slot";
		case kSaveState: return "Save game";
		case kLoadState: return "Load game";
		case kControls:  return "Controls...";
		case kSettings:  return "Settings...";
		case kGameLook:  return "Save look for this game";
		case kCommonLook: return "Use common look";
		case kRecenter:  return "Recenter screen";
		case kUpdate:    return "Update";
		case kDownloadPage: return "Download page";
		case kCloseItem: return "Close";
		default:         return "";
	}
}

std::string ValueText(int item)
{
	if (item == kSlot)
		return std::to_string(g_slot) +
		       (emu::StateExists(g_slot) ? "  (used)" : "  (empty)");
	if (item == kGameLook)
		return g_game_look == 2 ? "saved" : g_game_look == 3 ? "save changes"
		     : (g_game_look == 0 ? "no game" : "");
	if (item == kCommonLook)
		return g_game_look == 1 ? "in use" : "";
	if (item == kUpdate)
		return UpdateValue();
	if (item == kDownloadPage)
		return "browser";
	return std::string();
}

Action UpdateOptions(int vertical, float horizontal, bool activate)
{
	if (vertical != 0)
	{
		g_selected = (g_selected + vertical + kItemCount) % kItemCount;
		g_dirty = true;
	}

	if (horizontal != 0.0f && !g_mode_held && g_selected == kSlot)
	{
		g_slot = (g_slot + (horizontal > 0.0f ? 1 : emu::kStateSlots - 1)) %
		         emu::kStateSlots;
		g_dirty = true;
	}

	if (!activate)
		return Action::None;

	g_dirty = true;

	switch (g_selected)
	{
		case kRecenter:  return Action::Recenter;

		case kUpdate:
			// Nothing to do while it is already busy or there is nothing new.
			if (g_update_state == kUpDownloading || g_update_state == kUpChecking ||
			    g_update_state == kUpToDate)
				break;
			return Action::UpdateNow;

		case kDownloadPage: return Action::OpenDownloadPage;

		case kGameLook:
			if (g_game_look != 0)
				return Action::SaveGameLook;
			break;

		case kCommonLook:
			if (g_game_look >= 2)
				return Action::ForgetGameLook;
			break;
		case kCloseItem: Close(); break;

		case kSaveState:
			g_message_timer = 3.0f;
			return Action::SaveState;

		case kLoadState:
			g_message_timer = 3.0f;
			return Action::LoadState;

		case kLoadRom:
			g_page = Page::Roms;
			g_rom_selected = 0;
			g_rom_scroll = 0;
			break;

		case kControls:
			g_page = Page::Controls;
			g_control_selected = 0;
			break;

		case kSettings:
			g_page = Page::Settings;
			g_setting_selected = 0;
			break;

		default: break;
	}

	return Action::None;
}

void DrawOptions(uint16_t *pixels, int width, int height)
{
	DrawHeader(pixels, width, height, "VR OPTIONS");

	for (int item = 0; item < kItemCount; item++)
		DrawRow(pixels, width, height, kOptionFirstRow + item * kOptionRowHeight,
		        item == g_selected, LabelText(item), ValueText(item), kOptionScale);
}

// --- settings page ------------------------------------------------------------

const char *SettingLabel(int item)
{
	switch (item)
	{
		case kDistance:     return "3D comfort (distance)";
		case kWidth:        return "Screen size";
		case kStereo:       return "Stereo depth";
		case kDepthMode:    return "Depth mode";
		case kSmoothing:    return "Smoothing";
		case kSaveLook:     return "Save look for this game";
		case kAutoLook:     return "Auto look (from demo)";
		case kRedoAutoLook: return "Redo auto look now";
		case kLineParallax: return "Line parallax";
		case kSpriteVolume: return "Sprite volume";
		case kUpscale:      return "Pixel art filter";
		case kScreenEffect: return "Screen effect";
		case kScanWidth:    return "  Scanline width";
		case kScanDark:     return "  Scanline darkness";
		case kCrtMask:      return "  CRT mask";
		case kDepthBlur:    return "Depth blur";
		case kEdgeFade:     return "Edge fade";
		case kPassthrough:  return "Room around";
		case kGamma:        return "Gamma";
		case kCrossfeed:    return "Headphone crossfeed";
		case kSoundChip:    return "Sound chip";
		case kSoundFilter:  return "Sound filter";
		case kRomFolder:    return "ROM folder...";
		case kStorage:      return "Storage access";
		case kDisplayRate:   return "Display rate";
		case kResolution:    return "Resolution";
		case kLanguage:      return "Language";
		case kResetDefaults: return "Reset to defaults";
		case kSettingsBack: return "< Back";
		default:            return "";
	}
}

std::string SettingValue(const vr::ScreenGeometry &screen, int item)
{
	switch (item)
	{
		case kDistance:  return Format("%.1f m", screen.radius);
		case kWidth:     return Format("%.0f deg", screen.central_angle * 57.2958f);
		case kStereo:    return screen.stereo <= 0.0005f
		                        ? std::string("off")
		                        : Format("%.0f mm", screen.stereo * 1000.0f);
		case kDepthMode: return screen.layer_split ? std::string("Layers")
		                                           : std::string("Warp");
		case kSmoothing:
		{
			static const char *kNames[] = {"Pixels", "Sharp", "Smooth", "Softer",
			                               "Soft"};
			return kNames[std::clamp(screen.filter, 0, vr::kFilterCount - 1)];
		}
		case kResolution:
		{
			static const char *kNames[] = {"High", "Medium", "Low"};
			return kNames[std::clamp(screen.resolution, 0, vr::kResolutionCount - 1)];
		}
		case kDisplayRate:
		{
			const int rate = vr::kDisplayRates[std::clamp(screen.display_rate, 0,
			                                              vr::kDisplayRateCount - 1)];
			return rate == 0 ? std::string("Auto") : Format("%.0f Hz", static_cast<float>(rate));
		}
		case kSaveLook:
			return g_game_look == 2 ? std::string("saved")
			     : g_game_look == 3 ? std::string("save changes")
			     : (g_game_look == 0 ? std::string("no game") : std::string());
		case kRedoAutoLook:
			return g_game_look == 0 ? std::string("no game") : std::string();
		case kAutoLook: return screen.auto_look ? std::string("on") : std::string("off");
		case kLineParallax: return screen.line_parallax ? std::string("on") : std::string("off");
		case kSpriteVolume:
		{
			static const char *kNames[] = {"off", "Low", "Medium", "High"};
			return kNames[std::clamp(screen.sprite_volume, 0, vr::kSpriteVolumeCount - 1)];
		}
		case kUpscale:   return screen.upscale ? std::string("xBR") : std::string("off");
		case kScanWidth:
		{
			static const char *kNames[] = {"Normal", "Thin", "Thinner", "Hairline"};
			return kNames[std::clamp(screen.scan_width, 0, vr::kScanWidthCount - 1)];
		}
		case kScanDark:
		{
			static const char *kNames[] = {"Light", "Medium", "Normal", "Strong"};
			return kNames[std::clamp(screen.scan_dark, 0, vr::kScanDarkCount - 1)];
		}
		case kCrtMask:
		{
			static const char *kNames[] = {"Soft", "Normal", "Strong"};
			return kNames[std::clamp(screen.crt_mask, 0, vr::kCrtMaskCount - 1)];
		}
		case kScreenEffect:
		{
			static const char *kNames[] = {"off", "Scanlines", "CRT"};
			return kNames[std::clamp(screen.screen_effect, 0, vr::kScreenEffectCount - 1)];
		}
		case kDepthBlur:
		{
			static const char *kNames[] = {"off", "Light", "Strong"};
			return kNames[std::clamp(screen.depth_blur, 0, vr::kDepthBlurCount - 1)];
		}
		case kEdgeFade:
			return screen.edge_fade <= 0
				? std::string("off")
				: Format("%.0f%%", vr::kEdgeFadeWidths[std::clamp(screen.edge_fade, 0,
				                                                  vr::kEdgeFadeCount - 1)] * 100.0f);
		case kPassthrough:
			if (!g_passthrough_available)
				return std::string("not available");
			return screen.passthrough ? std::string("on") : std::string("off");
		case kGamma:     return Format("%.2f", screen.gamma);
		case kCrossfeed: return screen.crossfeed ? "on" : "off";
		case kSoundChip:
		{
			static const char *kNames[] = {"Model 1", "Model 2", "Clean"};
			return kNames[std::clamp(screen.sound_chip, 0, 2)];
		}
		case kSoundFilter: return screen.sound_filter ? "Soft" : "off";
		case kLanguage:  return g_language == 1 ? "Italiano" : "English";
		case kRomFolder: return g_rom_dir;
		case kStorage:   return g_storage_access ? std::string("granted")
		                                         : std::string("not granted");
		default:         return std::string();
	}
}

Action UpdateSettings(vr::ScreenGeometry &screen, int vertical, float horizontal,
                      bool activate, float delta_seconds)
{
	if (vertical != 0)
	{
		g_setting_selected =
			(g_setting_selected + vertical + kSettingCount) % kSettingCount;
		g_dirty = true;
	}

	if (horizontal != 0.0f)
	{
		switch (g_setting_selected)
		{
			case kDistance:
				screen.radius =
					std::clamp(screen.radius + horizontal * 2.0f * delta_seconds,
					           vr::kMinRadius, vr::kMaxRadius);
				break;

			case kWidth:
				screen.central_angle =
					std::clamp(screen.central_angle + horizontal * 0.5f * delta_seconds,
					           vr::kMinAngle, vr::kMaxAngle);
				break;

			case kStereo:
				screen.stereo =
					std::clamp(screen.stereo + horizontal * 0.02f * delta_seconds,
					           0.0f, vr::kMaxStereo);
				break;

			case kGamma:
				screen.gamma =
					std::clamp(screen.gamma + horizontal * 0.5f * delta_seconds,
					           vr::kMinGamma, vr::kMaxGamma);
				break;

			case kCrossfeed:
				if (!g_mode_held)
					screen.crossfeed = horizontal > 0.0f;
				break;

			case kSoundChip:
				if (!g_mode_held)
					screen.sound_chip = std::clamp(screen.sound_chip + (horizontal > 0.0f ? 1 : -1), 0, 2);
				break;

			case kSoundFilter:
				if (!g_mode_held)
					screen.sound_filter = horizontal > 0.0f;
				break;

			case kDepthMode:
				// A toggle, so only act on the moment the stick is pushed.
				if (!g_mode_held)
					screen.layer_split = horizontal > 0.0f;
				break;

			case kSmoothing:
				if (!g_mode_held)
					screen.filter =
						std::clamp(screen.filter + (horizontal > 0.0f ? 1 : -1),
						           0, vr::kFilterCount - 1);
				break;

			case kResolution:
				if (!g_mode_held)
					screen.resolution =
						std::clamp(screen.resolution + (horizontal > 0.0f ? 1 : -1),
						           0, vr::kResolutionCount - 1);
				break;

			case kDisplayRate:
				if (!g_mode_held)
					screen.display_rate =
						std::clamp(screen.display_rate + (horizontal > 0.0f ? 1 : -1),
						           0, vr::kDisplayRateCount - 1);
				break;

			case kLineParallax:
				if (!g_mode_held)
					screen.line_parallax = horizontal > 0.0f;
				break;

			case kAutoLook:
				if (!g_mode_held)
					screen.auto_look = horizontal > 0.0f;
				break;

			case kLanguage:
				if (!g_mode_held)
				{
					const int language = horizontal > 0.0f ? 1 : 0;
					if (language != g_language)
					{
						g_language = language;
						g_dirty = true;
					}
				}
				break;

			case kSpriteVolume:
				if (!g_mode_held)
					screen.sprite_volume =
						std::clamp(screen.sprite_volume + (horizontal > 0.0f ? 1 : -1),
						           0, vr::kSpriteVolumeCount - 1);
				break;

			case kUpscale:
				if (!g_mode_held)
					screen.upscale = horizontal > 0.0f ? 1 : 0;
				break;

			case kScreenEffect:
				if (!g_mode_held)
					screen.screen_effect =
						std::clamp(screen.screen_effect + (horizontal > 0.0f ? 1 : -1),
						           0, vr::kScreenEffectCount - 1);
				break;

			case kScanWidth:
				if (!g_mode_held)
					screen.scan_width =
						std::clamp(screen.scan_width + (horizontal > 0.0f ? 1 : -1),
						           0, vr::kScanWidthCount - 1);
				break;

			case kScanDark:
				if (!g_mode_held)
					screen.scan_dark =
						std::clamp(screen.scan_dark + (horizontal > 0.0f ? 1 : -1),
						           0, vr::kScanDarkCount - 1);
				break;

			case kCrtMask:
				if (!g_mode_held)
					screen.crt_mask =
						std::clamp(screen.crt_mask + (horizontal > 0.0f ? 1 : -1),
						           0, vr::kCrtMaskCount - 1);
				break;

			case kEdgeFade:
				if (!g_mode_held)
					screen.edge_fade =
						std::clamp(screen.edge_fade + (horizontal > 0.0f ? 1 : -1),
						           0, vr::kEdgeFadeCount - 1);
				break;

			case kPassthrough:
				if (!g_mode_held && g_passthrough_available)
					screen.passthrough = horizontal > 0.0f;
				break;

			case kDepthBlur:
				if (!g_mode_held)
					screen.depth_blur =
						std::clamp(screen.depth_blur + (horizontal > 0.0f ? 1 : -1),
						           0, vr::kDepthBlurCount - 1);
				break;

			default:
				break;
		}
	}

	if (!activate)
		return Action::None;

	g_dirty = true;

	switch (g_setting_selected)
	{
		case kRomFolder:
			g_chosen_folder = g_rom_dir;
			return Action::OpenFolder;

		case kStorage:
			return Action::GrantStorage;

		case kSaveLook:
			if (g_game_look != 0)
				return Action::SaveGameLook;
			break;

		case kRedoAutoLook:
			if (g_game_look != 0)
			{
				Close();
				return Action::RedoAutoLook;
			}
			break;

		case kResetDefaults:
			// Every picture setting back to how it ships.  The ROM folder and
			// the controls are left alone: they are not about the picture.
			screen = vr::ScreenGeometry();
			g_dirty = true;
			return Action::SettingsReset;

		case kSettingsBack:
			g_page = Page::Options;
			break;

		default:
			break;
	}

	return Action::None;
}

void DrawSettings(const vr::ScreenGeometry &screen, uint16_t *pixels,
                  int width, int height)
{
	DrawHeader(pixels, width, height, "SETTINGS");

	// More settings than fit, so the list scrolls to keep the selected one
	// in view, with marks where there is more above or below.
	constexpr int kSettingRowHeight = 54;
	constexpr int kSettingScale = 3;
	const int visible = std::max(1, (height - 60 - kOptionFirstRow - 40) / kSettingRowHeight);

	if (g_setting_selected < g_setting_scroll)
		g_setting_scroll = g_setting_selected;
	if (g_setting_selected >= g_setting_scroll + visible)
		g_setting_scroll = g_setting_selected - visible + 1;
	g_setting_scroll = std::clamp(g_setting_scroll, 0, std::max(0, kSettingCount - visible));

	for (int row = 0; row < visible && g_setting_scroll + row < kSettingCount; row++)
	{
		const int item = g_setting_scroll + row;
		DrawRow(pixels, width, height, kOptionFirstRow + row * kSettingRowHeight,
		        item == g_setting_selected, SettingLabel(item),
		        SettingValue(screen, item), kSettingScale);
	}

	const bool above = g_setting_scroll > 0;
	const bool below = g_setting_scroll + visible < kSettingCount;
	if (above || below)
	{
		const std::string more = above && below ? "more ^v" : (above ? "more ^" : "more v");
		DrawText(pixels, width, height, width - kMarginX - TextWidth(more, 2),
		         kOptionFirstRow + visible * kSettingRowHeight - 6, more, kDimText, 2);
	}
}

// --- controls page ------------------------------------------------------------

const char *ButtonName(int button)
{
	static const char *kNames[emu::BTN_COUNT] = {
		"Up", "Down", "Left", "Right", "A", "B", "C", "X",
		"Y", "Z", "Start", "Mode"
	};

	if (button < 0 || button >= emu::BTN_COUNT)
		return "-";
	return kNames[button];
}

int ControlEntryCount() { return input::kPhysicalCount + 3; }

Action UpdateControls(int vertical, float horizontal, bool activate)
{
	const int count = ControlEntryCount();

	if (vertical != 0)
	{
		g_control_selected = (g_control_selected + vertical + count) % count;
		g_dirty = true;
	}

	if (horizontal != 0.0f && !g_mode_held && g_control_selected < input::kPhysicalCount)
	{
		// Cycles through the Mega Drive buttons and back round through "none".
		const int step = horizontal > 0.0f ? 1 : -1;
		const int span = emu::BTN_COUNT + 1;
		int next = input::Binding(g_control_selected) + 1 + step;
		next = (next % span + span) % span;

		input::SetBinding(g_control_selected, next - 1);
		g_dirty = true;
		return Action::BindingsChanged;
	}

	if (!activate)
		return Action::None;

	g_dirty = true;

	if (g_control_selected == input::kPhysicalCount)
	{
		g_page = Page::Pad;
		g_pad_selected = 0;
		return Action::None;
	}

	if (g_control_selected == input::kPhysicalCount + 1)
	{
		input::ResetBindings();
		return Action::BindingsChanged;
	}

	if (g_control_selected == input::kPhysicalCount + 2)
		g_page = Page::Options;

	return Action::None;
}

void DrawControls(uint16_t *pixels, int width, int height)
{
	DrawHeader(pixels, width, height, "CONTROLS");

	DrawText(pixels, width, height, kMarginX, kDividerY + 14,
	         "Left stick is always the d-pad.", kDimText, kRomScale);

	for (int index = 0; index < ControlEntryCount(); index++)
	{
		const int y = kRomFirstRow + 34 + index * kControlRowHeight;
		const bool selected = index == g_control_selected;

		std::string label;
		std::string value;

		if (index < input::kPhysicalCount)
		{
			label = input::PhysicalName(index);
			value = ButtonName(input::Binding(index));
		}
		else if (index == input::kPhysicalCount)
			label = "Xbox pad...";
		else if (index == input::kPhysicalCount + 1)
			label = "Reset to defaults";
		else
			label = "< Back";

		DrawRow(pixels, width, height, y, selected, label, value, kControlScale);
	}
}

// --- the Xbox pad ----------------------------------------------------------------


int PadEntryCount() { return input::kPadKeyCount + 2; }

// The console buttons a pad button can take, "none" first.
int NextPadButton(int current, int step)
{
	std::vector<int> choices = {-1};
	for (int button = emu::BTN_RIGHT + 1; button < emu::BTN_COUNT; button++)
		choices.push_back(button);
	int at = 0;
	for (int i = 0; i < static_cast<int>(choices.size()); i++)
		if (choices[i] == current)
			at = i;
	const int count = static_cast<int>(choices.size());
	return choices[((at + step) % count + count) % count];
}

Action UpdatePad(int vertical, float horizontal, bool activate)
{
	const int count = PadEntryCount();
	if (vertical != 0)
	{
		g_pad_selected = (g_pad_selected + vertical + count) % count;
		g_dirty = true;
	}

	if (horizontal != 0.0f && !g_mode_held && g_pad_selected < input::kPadKeyCount)
	{
		input::SetPadBinding(g_pad_selected,
		                     NextPadButton(input::PadBinding(g_pad_selected), horizontal > 0.0f ? 1 : -1));
		g_dirty = true;
		return Action::BindingsChanged;
	}

	if (!activate)
		return Action::None;
	g_dirty = true;

	if (g_pad_selected == input::kPadKeyCount)
	{
		input::ResetPadBindings();
		return Action::BindingsChanged;
	}
	if (g_pad_selected == input::kPadKeyCount + 1)
		g_page = Page::Controls;
	return Action::None;
}

void DrawPad(uint16_t *pixels, int width, int height)
{
	DrawHeader(pixels, width, height, "XBOX PAD");

	DrawText(pixels, width, height, kMarginX, kDividerY + 14,
	         "D-pad and left stick steer; LT/RT save and load.", kDimText, kRomScale);

	for (int index = 0; index < PadEntryCount(); index++)
	{
		const int y = kRomFirstRow + 34 + index * kControlRowHeight;
		std::string label, value;
		if (index < input::kPadKeyCount)
		{
			label = input::PadKeyName(index);
			value = ButtonName(input::PadBinding(index));
		}
		else if (index == input::kPadKeyCount)
			label = "Reset to defaults";
		else
			label = "< Back";
		DrawRow(pixels, width, height, y, index == g_pad_selected, label, value, kControlScale);
	}
}

// --- ROM browser --------------------------------------------------------------

Action UpdateRoms(int vertical, bool activate, int height)
{
	// One past the end is the way back out.
	const int count = static_cast<int>(g_roms.size()) + 1;

	if (vertical != 0)
	{
		g_rom_selected = (g_rom_selected + vertical + count) % count;
		g_dirty = true;

		const int rows = VisibleRomRows(height);
		g_rom_scroll = std::clamp(g_rom_scroll, g_rom_selected - rows + 1, g_rom_selected);
		g_rom_scroll = std::clamp(g_rom_scroll, 0, std::max(0, count - rows));
	}

	if (!activate)
		return Action::None;

	g_dirty = true;

	if (g_rom_selected >= static_cast<int>(g_roms.size()))
	{
		g_page = Page::Options;
		return Action::None;
	}

	g_chosen_rom = g_roms[g_rom_selected];
	g_message_timer = 3.0f;
	g_page = Page::Options;
	return Action::LoadRom;
}

void DrawRoms(uint16_t *pixels, int width, int height)
{
	DrawHeader(pixels, width, height, "LOAD ROM");

	if (g_roms.empty())
		DrawText(pixels, width, height, kMarginX, kRomFirstRow,
		         "No ROMs in this folder", kDimText, kRomScale);

	const int rows = VisibleRomRows(height);
	const int count = static_cast<int>(g_roms.size()) + 1;
	const int available = width - 2 * kMarginX;

	for (int row = 0; row < rows; row++)
	{
		const int index = g_rom_scroll + row;
		if (index >= count)
			break;

		const int y = kRomFirstRow + row * kRomRowHeight;
		const bool selected = index == g_rom_selected;

		if (selected)
			FillRect(pixels, width, height, kMarginX - 16, y - 6,
			         width - 2 * (kMarginX - 16),
			         kFontHeight * kRomScale + 12, kHighlight);

		const std::string label = index < static_cast<int>(g_roms.size())
			? Elide(g_roms[index], available, kRomScale)
			: std::string("< Back");

		DrawText(pixels, width, height, kMarginX, y, label,
		         selected ? kText : kDimText, kRomScale);
	}
}

// --- folder browser -----------------------------------------------------------

// "Use this folder", then the parent, then whatever is inside.
int FolderEntryCount() { return 2 + static_cast<int>(g_subfolders.size()); }

Action UpdateFolders(int vertical, bool activate, int height)
{
	const int count = FolderEntryCount();

	if (vertical != 0)
	{
		g_folder_selected = (g_folder_selected + vertical + count) % count;
		g_dirty = true;

		const int rows = VisibleRomRows(height);
		g_folder_scroll = std::clamp(g_folder_scroll, g_folder_selected - rows + 1,
		                             g_folder_selected);
		g_folder_scroll = std::clamp(g_folder_scroll, 0, std::max(0, count - rows));
	}

	if (!activate)
		return Action::None;

	g_dirty = true;

	if (g_folder_selected == 0)
	{
		g_rom_dir = g_folder;
		g_page = Page::Settings;
		g_message_timer = 3.0f;
		return Action::UseFolder;
	}

	if (g_folder_selected == 1)
	{
		const size_t slash = g_folder.rfind('/');
		g_chosen_folder =
			(slash == std::string::npos || slash == 0) ? "/" : g_folder.substr(0, slash);
	}
	else
	{
		g_chosen_folder = (g_folder == "/" ? "" : g_folder) + "/" +
		                  g_subfolders[g_folder_selected - 2];
	}

	return Action::OpenFolder;
}

void DrawFolders(uint16_t *pixels, int width, int height)
{
	DrawHeader(pixels, width, height, "ROM FOLDER");

	const int available = width - 2 * kMarginX;
	DrawText(pixels, width, height, kMarginX, kDividerY + 14,
	         Elide(g_folder, available, kRomScale), kText, kRomScale);

	const int rows = VisibleRomRows(height) - 1;
	const int count = FolderEntryCount();

	for (int row = 0; row < rows; row++)
	{
		const int index = g_folder_scroll + row;
		if (index >= count)
			break;

		const int y = kRomFirstRow + 28 + row * kRomRowHeight;
		const bool selected = index == g_folder_selected;

		if (selected)
			FillRect(pixels, width, height, kMarginX - 16, y - 6,
			         width - 2 * (kMarginX - 16),
			         kFontHeight * kRomScale + 12, kHighlight);

		std::string label;
		if (index == 0)
			label = "[ Use this folder ]";
		else if (index == 1)
			label = "..";
		else
			label = Elide(g_subfolders[index - 2], available, kRomScale);

		DrawText(pixels, width, height, kMarginX, y, label,
		         selected ? kText : kDimText, kRomScale);
	}
}

} // namespace

// --- interface ----------------------------------------------------------------

void Toggle()
{
	g_open = !g_open;
	g_page = Page::Options;
	g_dirty = true;
}

void OpenRomList()
{
	g_open = true;
	g_page = Page::Roms;
	g_rom_selected = 0;
	g_rom_scroll = 0;
	g_dirty = true;
}

void Close()
{
	g_open = false;
	g_dirty = true;
}

bool IsOpen() { return g_open; }

int SelectedSlot() { return g_slot; }

void SetRomList(std::vector<std::string> names)
{
	g_roms = std::move(names);
	g_rom_selected = 0;
	g_rom_scroll = 0;
	g_dirty = true;
}

const std::string &SelectedRom() { return g_chosen_rom; }

void SetRomDir(std::string path)
{
	g_rom_dir = std::move(path);
	g_dirty = true;
}

void SetFolderList(std::string path, std::vector<std::string> subfolders)
{
	g_folder = std::move(path);
	g_subfolders = std::move(subfolders);
	g_folder_selected = 0;
	g_folder_scroll = 0;
	g_page = Page::Folders;
	g_dirty = true;
}

const std::string &CurrentFolder() { return g_folder; }
const std::string &ChosenFolder() { return g_chosen_folder; }

// --- the big blocky font ------------------------------------------------------
//
// Five by seven, drawn as solid squares with a dark shadow down and to the
// right, the way block games letter their screens.

struct BlockGlyph { char c; uint8_t rows[7]; };

constexpr BlockGlyph kBlockGlyphs[] = {
	{'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
	{'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
	{'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
	{'D', {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}},
	{'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
	{'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
	{'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
	{'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
	{'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
	{'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}},
	{'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
	{'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
	{'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
	{'N', {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}},
	{'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
	{'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
	{'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
	{'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
	{'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
	{'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
	{'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
	{'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
	{'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}},
	{'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
	{'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
	{'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
	{'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
	{'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
	{'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
	{'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
	{'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
	{'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
	{'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
	{'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
	{'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
	{'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
	{'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
	{'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}},
	{'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
	{'!', {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04}},
};

const uint8_t *BlockRows(char c)
{
	if (c >= 'a' && c <= 'z')
		c = static_cast<char>(c - 'a' + 'A');
	for (const BlockGlyph &glyph : kBlockGlyphs)
		if (glyph.c == c)
			return glyph.rows;
	return nullptr;   // a space, or anything not drawn
}

// Each character is six blocks wide with its gap.
int BlockTextWidth(const std::string &text, int block)
{
	return text.empty() ? 0 : static_cast<int>(text.size()) * 6 * block - block;
}

void DrawBlockText(uint16_t *pixels, int width, int height, int x, int y,
                   const std::string &text, uint16_t colour, uint16_t shadow, int block)
{
	const int offset = std::max(1, block / 3);
	for (int pass = 0; pass < 2; pass++)
	{
		const int dx = pass == 0 ? offset : 0;
		const uint16_t fill = pass == 0 ? shadow : colour;
		int pen = x;
		for (char c : text)
		{
			if (const uint8_t *rows = BlockRows(c))
				for (int row = 0; row < 7; row++)
					for (int column = 0; column < 5; column++)
						if (rows[row] & (0x10 >> column))
							FillRect(pixels, width, height, pen + column * block + dx,
							         y + row * block + dx, block, block, fill);
			pen += 6 * block;
		}
	}
}

// --- the busy screen ------------------------------------------------------------

bool g_busy = false;
float g_busy_progress = 0.0f;
float g_busy_time = 0.0f;
int g_busy_shown = -1;   // what was last drawn, to redraw only on a change

int BusyStamp()
{
	const int percent = static_cast<int>(g_busy_progress * 100.0f);
	const int dots = static_cast<int>(g_busy_time * 2.5f) % 4;
	return percent * 4 + dots;
}

void DrawBusy(uint16_t *pixels, int width, int height)
{
	constexpr uint16_t kBusyBack = 0x0841;
	constexpr uint16_t kWhite = 0xFFFF;
	constexpr uint16_t kShadow = 0x39E7;
	constexpr uint16_t kGreen = 0x87E7;     // bright, like an experience bar
	constexpr uint16_t kGreenDark = 0x3320;
	constexpr uint16_t kGrey = 0xBDF7;

	FillRect(pixels, width, height, 0, 0, width, height, kBusyBack);

	const std::string title = "AUTO SETUP 3D";
	constexpr int kTitleBlock = 11;
	DrawBlockText(pixels, width, height, (width - BlockTextWidth(title, kTitleBlock)) / 2,
	              300, title, kWhite, kShadow, kTitleBlock);

	// The dots keep moving even while the percentage stands still.
	const int dots = static_cast<int>(g_busy_time * 2.5f) % 4;
	const std::string line = Tr("STUDYING THE DEMO");
	constexpr int kLineBlock = 5;
	const int line_x = (width - BlockTextWidth(line + "...", kLineBlock)) / 2;
	DrawBlockText(pixels, width, height, line_x, 450, line + std::string(dots, '.'), kGrey,
	              kShadow, kLineBlock);

	// A bar of blocks filling up.
	constexpr int kSegments = 20;
	constexpr int kSegment = 30;
	constexpr int kGap = 6;
	const int bar_width = kSegments * kSegment + (kSegments - 1) * kGap;
	const int bar_x = (width - bar_width) / 2;
	const int bar_y = 560;
	FillRect(pixels, width, height, bar_x - 12, bar_y - 12, bar_width + 24, kSegment + 24, kWhite);
	FillRect(pixels, width, height, bar_x - 6, bar_y - 6, bar_width + 12, kSegment + 12, kBusyBack);
	const int lit = static_cast<int>(g_busy_progress * kSegments + 0.5f);
	for (int segment = 0; segment < kSegments; segment++)
	{
		const int x = bar_x + segment * (kSegment + kGap);
		FillRect(pixels, width, height, x, bar_y, kSegment, kSegment,
		         segment < lit ? kGreen : kGreenDark);
	}

	const std::string percent = std::to_string(static_cast<int>(g_busy_progress * 100.0f)) + "%";
	DrawBlockText(pixels, width, height, (width - BlockTextWidth(percent, kLineBlock)) / 2,
	              640, percent, kGreen, kShadow, kLineBlock);

	g_busy_shown = BusyStamp();
}

float g_notice_timer = 0.0f;
std::string g_notice_text;
bool g_notice_dirty = false;

void ShowNotice(const std::string &text)
{
	g_notice_text = text;
	g_notice_timer = 2.0f;
	g_notice_dirty = true;
}

void TickNotice(float delta_seconds)
{
	if (g_busy)
	{
		g_busy_time += delta_seconds;
		if (BusyStamp() != g_busy_shown)
			g_notice_dirty = true;
	}
	if (g_notice_timer > 0.0f)
		g_notice_timer -= delta_seconds;
}

bool NoticeVisible() { return g_busy || g_notice_timer > 0.0f; }

void SetBusy(bool busy, float progress)
{
	if (busy != g_busy)
	{
		g_busy = busy;
		g_busy_time = 0.0f;
		g_notice_dirty = true;
		g_dirty = true;
		if (!busy)
			g_notice_timer = 0.0f;
	}
	g_busy_progress = std::clamp(progress, 0.0f, 1.0f);
	if (g_busy && BusyStamp() != g_busy_shown)
		g_notice_dirty = true;
}

bool Busy() { return g_busy; }

void SetLanguage(int language)
{
	g_language = language == 1 ? 1 : 0;
	g_dirty = true;
	g_notice_dirty = true;
}

int Language() { return g_language; }

void SetUpdateInfo(int state, int current, int latest, int progress)
{
	if (state != g_update_state || latest != g_update_latest ||
	    (state == kUpDownloading && progress != g_update_progress))
		g_dirty = true;
	g_update_state = state;
	g_update_current = current;
	g_update_latest = latest;
	g_update_progress = progress;
}

bool NoticeNeedsRedraw()
{
	const bool dirty = g_notice_dirty;
	g_notice_dirty = false;
	return dirty;
}

// Big text on a plain panel: it is seen at a glance, mid-game.  It shares the
// menu's image, so the menu is redrawn the next time it opens.
void DrawNotice(uint16_t *pixels, int width, int height)
{
	if (g_busy)
	{
		DrawBusy(pixels, width, height);
		g_dirty = true;
		return;
	}

	FillRect(pixels, width, height, 0, 0, width, height, kPanel);

	// Big when it fits; a size smaller, then split after its colon, when not.
	const std::string text = Tr(g_notice_text);
	const int room = width - 80;
	int scale = 7;
	while (scale > 5 && TextWidth(text, scale) > room)
		scale--;

	const size_t colon = text.find(": ");
	if (TextWidth(text, scale) > room && colon != std::string::npos)
	{
		while (scale > 3 && TextWidth(text.substr(colon + 2), scale) > room)
			scale--;
		const std::string first = Elide(text.substr(0, colon + 1), room, scale);
		const std::string second = Elide(text.substr(colon + 2), room, scale);
		DrawText(pixels, width, height, (width - TextWidth(first, scale)) / 2,
		         height / 2 - 12 * scale, first, kTitle, scale);
		DrawText(pixels, width, height, (width - TextWidth(second, scale)) / 2,
		         height / 2 + 2 * scale, second, kTitle, scale);
	}
	else
	{
		const std::string shown = Elide(text, room, scale);
		DrawText(pixels, width, height, (width - TextWidth(shown, scale)) / 2,
		         height / 2 - 5 * scale, shown, kTitle, scale);
	}

	g_dirty = true;
}

void SetGameLook(int state)
{
	if (state != g_game_look)
		g_dirty = true;
	g_game_look = state;
}

void SetPassthroughAvailable(bool available)
{
	if (available != g_passthrough_available)
		g_dirty = true;
	g_passthrough_available = available;
}

void SetStorageAccess(bool granted)
{
	if (granted != g_storage_access)
		g_dirty = true;
	g_storage_access = granted;
}

Action Update(vr::ScreenGeometry &screen, int vertical, float horizontal,
              bool activate, float delta_seconds)
{
	if (!g_open)
		return Action::None;

	g_mode_held = g_mode_was_held && horizontal != 0.0f;
	g_mode_was_held = horizontal != 0.0f;

	if (g_message_timer > 0.0f)
	{
		g_message_timer -= delta_seconds;
		if (g_message_timer <= 0.0f)
			g_dirty = true;
	}

	if (screen.radius != g_last_radius || screen.central_angle != g_last_angle ||
	    screen.stereo != g_last_stereo || screen.gamma != g_last_gamma ||
	    screen.layer_split != (g_last_split == 1) || screen.filter != g_last_filter ||
	    EffectsKey(screen) != g_last_effects)
	{
		g_last_effects = EffectsKey(screen);
		g_last_radius = screen.radius;
		g_last_angle = screen.central_angle;
		g_last_stereo = screen.stereo;
		g_last_gamma = screen.gamma;
		g_last_split = screen.layer_split ? 1 : 0;
		g_last_filter = screen.filter;
		g_dirty = true;
	}

	// The browsers know the panel height from the last draw; 992 is what the
	// app uses and the only cost of being wrong is a scroll step.
	switch (g_page)
	{
		case Page::Settings:
			return UpdateSettings(screen, vertical, horizontal, activate, delta_seconds);
		case Page::Controls:
			return UpdateControls(vertical, horizontal, activate);
		case Page::Pad:
			return UpdatePad(vertical, horizontal, activate);
		case Page::Roms:
			return UpdateRoms(vertical, activate, 992);
		case Page::Folders:
			return UpdateFolders(vertical, activate, 992);
		default:
			return UpdateOptions(vertical, horizontal, activate);
	}
}

bool NeedsRedraw()
{
	const bool dirty = g_dirty;
	g_dirty = false;
	return dirty;
}

void Draw(const vr::ScreenGeometry &screen, uint16_t *pixels, int width, int height)
{
	FillRect(pixels, width, height, 0, 0, width, height, kPanel);
	FillRect(pixels, width, height, 0, 0, width, 4, kBorder);
	FillRect(pixels, width, height, 0, height - 4, width, 4, kBorder);
	FillRect(pixels, width, height, 0, 0, 4, height, kBorder);
	FillRect(pixels, width, height, width - 4, 0, 4, height, kBorder);

	switch (g_page)
	{
		case Page::Settings: DrawSettings(screen, pixels, width, height); break;
		case Page::Controls: DrawControls(pixels, width, height); break;
		case Page::Pad:      DrawPad(pixels, width, height); break;
		case Page::Roms:     DrawRoms(pixels, width, height); break;
		case Page::Folders:  DrawFolders(pixels, width, height); break;
		default:             DrawOptions(pixels, width, height); break;
	}

	const std::string footer = g_message_timer > 0.0f
		? emu::LastStateMessage()
		: std::string("Stick: move/change   A: select   Grip: grab");

	DrawText(pixels, width, height, kMarginX, height - 60, footer,
	         g_message_timer > 0.0f ? kTitle : kDimText, kRomScale * 2);
}

} // namespace menu
