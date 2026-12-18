// Game UI on RmlUi (docs/ui.md). One context the size of the window; documents are project .rml files with the
// engine's base stylesheet (data/ui/base.rcss) linked first; data models are JSON values the script sets, exposed
// to RmlUi through three generic variable definitions (scalar, list, table). Geometry is recorded into a UiFrame
// for the renderer, so nothing here touches the GPU except through Renderer's UI texture calls.
#include "ui/ui.h"

#include "core/log.h"
#include "render/renderer.h"
#include "terrain/terrain.h"
#include "ui/map.h"
#include "world/world.h"

#include <RmlUi/Core.h>
#include <RmlUi/Core/DataVariable.h>
#include <RmlUi/Core/DecorationTypes.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <stb_image.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>

namespace kairn::ui {

namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;

fs::path g_project, g_data;
Renderer* g_renderer = nullptr;
World* g_world = nullptr;
constexpr int kMapPixels = 1024;
const TerrainData* g_mapTerrain = nullptr; // the terrain the "#map" texture was made from
uint64_t g_mapRevision = 0;
bool g_mapMade = false, g_mapWaiting = false; // waiting: asked for before the terrain existed
bool g_textInput = false;

// ---------------- RmlUi interfaces ----------------

class SystemIf final : public Rml::SystemInterface {
public:
    double GetElapsedTime() override {
        static const auto t0 = std::chrono::steady_clock::now();
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }
    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override {
        if (type == Rml::Log::LT_ERROR || type == Rml::Log::LT_ASSERT) log::error("ui", "{}", message);
        else if (type == Rml::Log::LT_WARNING) log::warn("ui", "{}", message);
        else if (type == Rml::Log::LT_INFO || type == Rml::Log::LT_ALWAYS) log::info("ui", "{}", message);
        return true;
    }
    // "/x" is the project root, "kairn:x" the engine's data/ui folder, anything else relative to the referrer.
    void JoinPath(Rml::String& out, const Rml::String& document, const Rml::String& path) override {
        if (!path.empty() && path[0] == '#') out = path; // generated images ("#map")
        else if (path.rfind("kairn:", 0) == 0) out = (g_data / "ui" / path.substr(6)).string();
        else if (!path.empty() && path[0] == '/' && !fs::exists(path)) out = (g_project / path.substr(1)).string();
        else if (!path.empty() && path[0] == '/') out = path;
        else out = (fs::path(document).parent_path() / path).lexically_normal().string();
    }
    void ActivateKeyboard(Rml::Vector2f, float) override { g_textInput = true; }
    void DeactivateKeyboard() override { g_textInput = false; }
};

struct Geometry {
    std::vector<UiVertex> v;
    std::vector<uint32_t> i;
};

class RenderIf final : public Rml::RenderInterface {
public:
    UiFrame* frame = nullptr;
    bool scissorOn = false;
    int scissor[4] = {};
    int transform = -1;
    bool maskOn = false, maskSet = false;
    int mask[4] = {};
    uint32_t textures = 0;

    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> v, Rml::Span<const int> i) override {
        static_assert(sizeof(Rml::Vertex) == sizeof(UiVertex));
        auto* g = new Geometry;
        g->v.resize(v.size());
        std::memcpy(g->v.data(), v.data(), v.size() * sizeof(UiVertex));
        g->i.assign(i.begin(), i.end());
        return (Rml::CompiledGeometryHandle)g;
    }
    void RenderGeometry(Rml::CompiledGeometryHandle h, Rml::Vector2f t, Rml::TextureHandle tex) override {
        append(h, t, (uint32_t)tex, -1);
    }
    void ReleaseGeometry(Rml::CompiledGeometryHandle h) override { delete (Geometry*)h; }

    Rml::TextureHandle LoadTexture(Rml::Vector2i& dims, const Rml::String& source) override {
        if (!source.empty() && source[0] == '#') {
            if (source != "#map") {
                log::error("ui", "unknown generated image '{}' (there is \"#map\")", source);
                return 0;
            }
            std::vector<uint8_t> px;
            MapInfo info;
            if (!g_world || !renderMap(*g_world, kMapPixels, px, info)) {
                if (!g_mapWaiting) log::info("ui", "#map: waiting for the terrain");
                g_mapWaiting = true;
                return 0;
            }
            g_mapTerrain = g_world->terrain.get();
            g_mapRevision = g_mapTerrain ? g_mapTerrain->revision : 0;
            g_mapMade = true;
            g_mapWaiting = false;
            uint32_t id = g_renderer->createUiTexture((uint32_t)kMapPixels, (uint32_t)kMapPixels, px.data());
            dims = {kMapPixels, kMapPixels};
            textures += id != 0;
            return id;
        }
        int w = 0, h = 0, comp = 0;
        stbi_uc* px = stbi_load(source.c_str(), &w, &h, &comp, 4);
        if (!px) {
            log::error("ui", "{}: cannot load image ({}); png, jpg, tga and bmp work", source,
                       stbi_failure_reason() ? stbi_failure_reason() : "?");
            return 0;
        }
        for (int k = 0; k < w * h; ++k) { // RmlUi draws premultiplied alpha
            uint32_t a = px[k * 4 + 3];
            for (int c = 0; c < 3; ++c) px[k * 4 + c] = (stbi_uc)((px[k * 4 + c] * a + 127) / 255);
        }
        uint32_t id = g_renderer->createUiTexture((uint32_t)w, (uint32_t)h, px);
        stbi_image_free(px);
        dims = {w, h};
        textures += id != 0;
        return id;
    }
    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> src, Rml::Vector2i dims) override {
        uint32_t id = g_renderer->createUiTexture((uint32_t)dims.x, (uint32_t)dims.y, src.data());
        textures += id != 0;
        return id;
    }
    void ReleaseTexture(Rml::TextureHandle t) override {
        g_renderer->destroyUiTexture((uint32_t)t);
        textures -= textures > 0;
    }
    void EnableScissorRegion(bool on) override { scissorOn = on; }
    // Clip masks (overflow: hidden with border-radius or transforms) clip to the mask's bounding rectangle: rounded
    // corners aren't cut exactly, everything outside the box is.
    void EnableClipMask(bool on) override {
        maskOn = on;
        if (on) maskSet = false;
    }
    void RenderToClipMask(Rml::ClipMaskOperation op, Rml::CompiledGeometryHandle h, Rml::Vector2f t) override {
        if (!h || op == Rml::ClipMaskOperation::SetInverse) return;
        const Geometry& g = *(const Geometry*)h;
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (const UiVertex& v : g.v) {
            float x = v.x + t.x, y = v.y + t.y;
            if (transform >= 0 && frame) {
                const auto& m = frame->transforms[transform];
                float w = m[3] * x + m[7] * y + m[15];
                float tx = (m[0] * x + m[4] * y + m[12]) / (w != 0 ? w : 1);
                float ty = (m[1] * x + m[5] * y + m[13]) / (w != 0 ? w : 1);
                x = tx, y = ty;
            }
            x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
        }
        if (x1 < x0) return;
        int r[4] = {(int)std::floor(x0), (int)std::floor(y0), (int)std::ceil(x1 - std::floor(x0)), (int)std::ceil(y1 - std::floor(y0))};
        if (op == Rml::ClipMaskOperation::Intersect && maskSet) {
            int ax = std::max(mask[0], r[0]), ay = std::max(mask[1], r[1]);
            int bx = std::min(mask[0] + mask[2], r[0] + r[2]), by = std::min(mask[1] + mask[3], r[1] + r[3]);
            r[0] = ax, r[1] = ay, r[2] = std::max(0, bx - ax), r[3] = std::max(0, by - ay);
        }
        std::copy(r, r + 4, mask);
        maskSet = true;
    }
    void SetScissorRegion(Rml::Rectanglei r) override {
        scissor[0] = r.Left(), scissor[1] = r.Top(), scissor[2] = r.Width(), scissor[3] = r.Height();
    }
    void SetTransform(const Rml::Matrix4f* m) override {
        if (!m || !frame) {
            transform = -1;
            return;
        }
        std::array<float, 16> a;
        std::memcpy(a.data(), m->data(), sizeof(float) * 16); // column-major (RMLUI_MATRIX_ROW_MAJOR is off)
        frame->transforms.push_back(a);
        transform = (int)frame->transforms.size() - 1;
    }

    Rml::CompiledShaderHandle CompileShader(const Rml::String& name, const Rml::Dictionary& p) override {
        UiGradient g;
        bool repeating = Rml::Get(p, "repeating", false);
        if (name == "linear-gradient") {
            g.func = repeating ? 3 : 0;
            Rml::Vector2f p0 = Rml::Get(p, "p0", Rml::Vector2f(0.f)), p1 = Rml::Get(p, "p1", Rml::Vector2f(0.f));
            g.p[0] = p0.x, g.p[1] = p0.y, g.v[0] = p1.x - p0.x, g.v[1] = p1.y - p0.y;
        } else if (name == "radial-gradient") {
            g.func = repeating ? 4 : 1;
            Rml::Vector2f c = Rml::Get(p, "center", Rml::Vector2f(0.f)), r = Rml::Get(p, "radius", Rml::Vector2f(1.f));
            g.p[0] = c.x, g.p[1] = c.y, g.v[0] = 1.f / std::max(r.x, 1e-4f), g.v[1] = 1.f / std::max(r.y, 1e-4f);
        } else if (name == "conic-gradient") {
            g.func = repeating ? 5 : 2;
            Rml::Vector2f c = Rml::Get(p, "center", Rml::Vector2f(0.f));
            float a = Rml::Get(p, "angle", 0.f);
            g.p[0] = c.x, g.p[1] = c.y, g.v[0] = std::cos(a), g.v[1] = std::sin(a);
        } else {
            log::warn("ui", "decorator shader '{}' isn't supported (linear, radial and conic gradients are)", name);
            return 0;
        }
        auto it = p.find("color_stop_list");
        if (it == p.end() || it->second.GetType() != Rml::Variant::COLORSTOPLIST) return 0;
        const Rml::ColorStopList& stops = it->second.GetReference<Rml::ColorStopList>();
        g.stops = std::min((int)stops.size(), 16);
        for (int s = 0; s < g.stops; ++s) {
            g.pos[s] = stops[s].position.number;
            const Rml::ColourbPremultiplied& c = stops[s].color;
            g.color[s][0] = c.red / 255.f, g.color[s][1] = c.green / 255.f, g.color[s][2] = c.blue / 255.f,
            g.color[s][3] = c.alpha / 255.f;
        }
        if (g.stops == 0) return 0;
        return (Rml::CompiledShaderHandle) new UiGradient(g);
    }
    void RenderShader(Rml::CompiledShaderHandle s, Rml::CompiledGeometryHandle h, Rml::Vector2f t,
                      Rml::TextureHandle tex) override {
        if (!frame || !s) return;
        frame->gradients.push_back(*(const UiGradient*)s);
        append(h, t, (uint32_t)tex, (int)frame->gradients.size() - 1);
    }
    void ReleaseShader(Rml::CompiledShaderHandle s) override { delete (UiGradient*)s; }

private:
    void append(Rml::CompiledGeometryHandle h, Rml::Vector2f t, uint32_t tex, int gradient) {
        if (!frame || !h) return;
        const Geometry& g = *(const Geometry*)h;
        UiDraw d;
        d.firstIndex = (uint32_t)frame->indices.size();
        d.indexCount = (uint32_t)g.i.size();
        d.firstVertex = (uint32_t)frame->vertices.size();
        d.texture = tex;
        d.translate[0] = t.x, d.translate[1] = t.y;
        d.scissorOn = scissorOn;
        std::copy(scissor, scissor + 4, d.scissor);
        if (maskOn && maskSet) {
            if (!d.scissorOn) {
                std::copy(mask, mask + 4, d.scissor);
                d.scissorOn = true;
            } else {
                int ax = std::max(d.scissor[0], mask[0]), ay = std::max(d.scissor[1], mask[1]);
                int bx = std::min(d.scissor[0] + d.scissor[2], mask[0] + mask[2]);
                int by = std::min(d.scissor[1] + d.scissor[3], mask[1] + mask[3]);
                d.scissor[0] = ax, d.scissor[1] = ay, d.scissor[2] = std::max(0, bx - ax), d.scissor[3] = std::max(0, by - ay);
            }
            if (d.scissor[2] <= 0 || d.scissor[3] <= 0) return;
        }
        d.transform = transform;
        d.gradient = gradient;
        frame->vertices.insert(frame->vertices.end(), g.v.begin(), g.v.end());
        frame->indices.insert(frame->indices.end(), g.i.begin(), g.i.end());
        frame->draws.push_back(d);
    }
};

// ---------------- keys ----------------

struct KeyName {
    const char* name;
    Rml::Input::KeyIdentifier key;
};
const KeyName kKeys[] = {
    {"space", Rml::Input::KI_SPACE},     {"return", Rml::Input::KI_RETURN},   {"keypadenter", Rml::Input::KI_NUMPADENTER},
    {"escape", Rml::Input::KI_ESCAPE},   {"backspace", Rml::Input::KI_BACK},  {"tab", Rml::Input::KI_TAB},
    {"delete", Rml::Input::KI_DELETE},   {"insert", Rml::Input::KI_INSERT},   {"home", Rml::Input::KI_HOME},
    {"end", Rml::Input::KI_END},         {"pageup", Rml::Input::KI_PRIOR},    {"pagedown", Rml::Input::KI_NEXT},
    {"left", Rml::Input::KI_LEFT},       {"right", Rml::Input::KI_RIGHT},     {"up", Rml::Input::KI_UP},
    {"down", Rml::Input::KI_DOWN},
};

Rml::Input::KeyIdentifier keyFromControl(const std::string& control) {
    if (control.rfind("key:", 0) != 0) return Rml::Input::KI_UNKNOWN;
    std::string n = control.substr(4);
    if (n.size() == 1 && n[0] >= 'a' && n[0] <= 'z') return (Rml::Input::KeyIdentifier)(Rml::Input::KI_A + (n[0] - 'a'));
    if (n.size() == 1 && n[0] >= '0' && n[0] <= '9') return (Rml::Input::KeyIdentifier)(Rml::Input::KI_0 + (n[0] - '0'));
    if (n.size() >= 2 && n[0] == 'f' && std::all_of(n.begin() + 1, n.end(), ::isdigit)) {
        int f = std::stoi(n.substr(1));
        if (f >= 1 && f <= 12) return (Rml::Input::KeyIdentifier)(Rml::Input::KI_F1 + f - 1);
    }
    for (const KeyName& k : kKeys)
        if (n == k.name) return k.key;
    return Rml::Input::KI_UNKNOWN;
}

std::string keyName(int key) {
    if (key >= Rml::Input::KI_A && key <= Rml::Input::KI_Z) return std::string(1, char('a' + key - Rml::Input::KI_A));
    if (key >= Rml::Input::KI_0 && key <= Rml::Input::KI_9) return std::string(1, char('0' + key - Rml::Input::KI_0));
    if (key >= Rml::Input::KI_F1 && key <= Rml::Input::KI_F12) return "f" + std::to_string(key - Rml::Input::KI_F1 + 1);
    for (const KeyName& k : kKeys)
        if (key == k.key) return k.name;
    return "";
}

// ---------------- data models ----------------

Rml::VariableDefinition* defFor(const json& j);

class ScalarDef final : public Rml::VariableDefinition {
public:
    ScalarDef() : VariableDefinition(Rml::DataVariableType::Scalar) {}
    bool Get(void* ptr, Rml::Variant& out) override {
        const json& j = *(const json*)ptr;
        if (j.is_boolean()) out = j.get<bool>();
        else if (j.is_number_integer()) out = j.get<int64_t>();
        else if (j.is_number()) { // Luau numbers are doubles: whole ones show as "100", not "100.000"
            double d = j.get<double>();
            if (d == std::floor(d) && std::abs(d) < 1e15) out = (int64_t)d;
            else out = d;
        }
        else if (j.is_string()) out = j.get<std::string>();
        else out = Rml::String();
        return true;
    }
    bool Set(void* ptr, const Rml::Variant& v) override { // two-way bindings (data-value on inputs and sliders)
        json& j = *(json*)ptr;
        if (j.is_boolean()) j = v.Get<bool>();
        else if (j.is_number()) j = v.Get<double>();
        else if (v.GetType() == Rml::Variant::BOOL) j = v.Get<bool>();
        else if (v.GetType() == Rml::Variant::STRING) j = v.Get<Rml::String>();
        else j = v.Get<double>();
        return true;
    }
};

class ListDef final : public Rml::VariableDefinition {
public:
    ListDef() : VariableDefinition(Rml::DataVariableType::Array) {}
    int Size(void* ptr) override { return (int)((const json*)ptr)->size(); }
    Rml::DataVariable Child(void* ptr, const Rml::DataAddressEntry& a) override {
        json& j = *(json*)ptr;
        if (a.name == "size") return Rml::MakeLiteralIntVariable((int)j.size());
        if (a.index < 0 || a.index >= (int)j.size()) return {};
        return Rml::DataVariable(defFor(j[a.index]), &j[a.index]);
    }
};

class TableDef final : public Rml::VariableDefinition {
public:
    TableDef() : VariableDefinition(Rml::DataVariableType::Struct) {}
    Rml::DataVariable Child(void* ptr, const Rml::DataAddressEntry& a) override {
        json& j = *(json*)ptr;
        auto it = j.find(a.name);
        if (it == j.end()) return {};
        return Rml::DataVariable(defFor(*it), &*it);
    }
    Rml::StringList ReflectMemberNames() override { return {}; }
};

ScalarDef g_scalar;
ListDef g_list;
TableDef g_table;
Rml::VariableDefinition* defFor(const json& j) {
    if (j.is_array()) return &g_list;
    if (j.is_object()) return &g_table;
    return &g_scalar;
}
const char* kindOf(const json& j) { return j.is_array() ? "a list" : j.is_object() ? "a table" : "a value"; }

json fromVariant(const Rml::Variant& v) {
    switch (v.GetType()) {
    case Rml::Variant::BOOL: return v.Get<bool>();
    case Rml::Variant::STRING: return v.Get<Rml::String>();
    case Rml::Variant::NONE: return nullptr;
    default: return v.Get<double>();
    }
}

struct Model {
    std::string name;
    json data = json::object();
    Rml::DataModelHandle handle;
    std::map<std::string, Callback> functions;
    std::set<std::string> boundFunctions;
};

// ---------------- documents ----------------

json eventJson(Rml::Event& e, Rml::Element* match) {
    json ev = {{"type", e.GetType()}};
    if (match && !match->GetId().empty()) ev["id"] = match->GetId();
    if (Rml::Element* t = e.GetTargetElement(); t && !t->GetId().empty()) ev["target"] = t->GetId();
    const Rml::Dictionary& p = e.GetParameters();
    if (auto it = p.find("value"); it != p.end()) ev["value"] = fromVariant(it->second);
    if (auto it = p.find("key_identifier"); it != p.end()) ev["key"] = keyName(it->second.Get<int>());
    if (auto it = p.find("mouse_x"); it != p.end()) ev["x"] = it->second.Get<double>();
    if (auto it = p.find("mouse_y"); it != p.end()) ev["y"] = it->second.Get<double>();
    if (auto it = p.find("button"); it != p.end()) ev["button"] = it->second.Get<int>();
    return ev;
}

struct Listener final : Rml::EventListener {
    std::string selector, event;
    Callback fn;
    void ProcessEvent(Rml::Event& e) override {
        Rml::Element* t = e.GetTargetElement();
        if (!t) return;
        Rml::Element* match = selector.empty() ? t : t->Matches(selector) ? t : t->Closest(selector);
        if (match) fn(json::array({eventJson(e, match)}));
    }
};

struct Doc {
    uint32_t id = 0;
    std::string path; // as given (project-relative)
    fs::path file;
    Rml::ElementDocument* el = nullptr;
    bool shown = false, modal = false, input = false;
    std::vector<std::unique_ptr<Listener>> listeners;
};

SystemIf g_system;
RenderIf g_render;
Rml::Context* g_ctx = nullptr;
std::map<uint32_t, std::unique_ptr<Doc>> g_docs;
std::map<std::string, std::unique_ptr<Model>> g_models;
uint32_t g_nextDoc = 1;
UiFrame g_frame;
bool g_haveFrame = false;
uint32_t g_pixelW = 0, g_pixelH = 0;
float g_ms = 0;
std::vector<std::string> g_fonts;

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// The document's RML with the engine's base stylesheet linked first, so the project's own styles override it.
std::string withBase(std::string rml) {
    std::string lower = rml;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    size_t head = lower.find("<head>");
    const std::string link = "<link type=\"text/rcss\" href=\"kairn:base.rcss\"/>";
    if (head != std::string::npos) rml.insert(head + 6, link);
    return rml;
}

void applyShow(Doc& d) {
    if (!d.el) return;
    d.el->SetProperty("pointer-events", d.input ? "auto" : "none");
    if (d.shown) d.el->Show(d.modal ? Rml::ModalFlag::Modal : Rml::ModalFlag::None,
                            d.modal ? Rml::FocusFlag::Auto : Rml::FocusFlag::None);
    else d.el->Hide();
}

void detach(Doc& d) {
    if (!d.el) return;
    for (auto& l : d.listeners) d.el->RemoveEventListener(l->event, l.get(), true);
    d.el->Close();
    d.el = nullptr;
}

bool load(Doc& d) {
    std::error_code ec;
    if (!fs::exists(d.file, ec)) return false;
    Rml::ElementDocument* el = g_ctx->LoadDocumentFromMemory(withBase(readFile(d.file)), d.file.string());
    if (!el) return false;
    d.el = el;
    for (auto& l : d.listeners) d.el->AddEventListener(l->event, l.get(), true);
    applyShow(d);
    return true;
}

Doc* findDoc(uint32_t id) {
    auto it = g_docs.find(id);
    return it == g_docs.end() ? nullptr : it->second.get();
}

void loadFonts(const fs::path& dir, bool engineFonts) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return;
    std::vector<fs::path> files;
    for (auto& e : fs::recursive_directory_iterator(dir, ec)) {
        std::string ext = e.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext == ".ttf" || ext == ".otf") files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    for (const fs::path& f : files) {
        if (std::find(g_fonts.begin(), g_fonts.end(), f.string()) != g_fonts.end()) continue;
        bool fallback = engineFonts && f.filename().string().find("Regular") != std::string::npos;
        if (Rml::LoadFontFace(f.string(), fallback)) g_fonts.push_back(f.string());
        else log::error("ui", "{}: cannot load font", f.string());
    }
}

void setDensity() {
    if (!g_ctx || !g_pixelH) return;
    // 1dp is a pixel at 1080 rows: layouts written in dp scale with the window height.
    g_ctx->SetDensityIndependentPixelRatio(std::max(0.25f, g_pixelH / 1080.f));
}

} // namespace

// ---------------- lifecycle ----------------

bool init(const fs::path& projectDir, const fs::path& engineDataDir, Renderer& renderer, World& world) {
    g_world = &world;
    g_project = projectDir;
    g_data = engineDataDir;
    g_renderer = &renderer;
    Rml::SetSystemInterface(&g_system);
    Rml::SetRenderInterface(&g_render);
    if (!Rml::Initialise()) {
        log::error("ui", "RmlUi failed to start; game UI is off");
        return false;
    }
    loadFonts(g_data / "fonts", true);
    loadFonts(g_project / "fonts", false);
    loadFonts(g_project / "ui", false);
    g_ctx = Rml::CreateContext("game", {(int)std::max(1u, g_pixelW), (int)std::max(1u, g_pixelH)});
    setDensity();
    log::info("ui", "RmlUi {} ready, {} font{}", Rml::GetVersion(), g_fonts.size(), g_fonts.size() == 1 ? "" : "s");
    return g_ctx != nullptr;
}

// ---------------- the director's overlay ----------------
namespace {
Rml::ElementDocument* g_overlayDoc = nullptr;
bool g_overlayFailed = false, g_hudHidden = false, g_hudHiddenByApp = false;
Overlay g_overlay;

std::string escapeRml(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else if (c == '&') o += "&amp;";
        else o += c;
    }
    return o;
}

void closeOverlay() {
    if (g_overlayDoc) g_overlayDoc->Close();
    g_overlayDoc = nullptr;
}

void applyHudHidden() {
    for (auto& [id, d] : g_docs) {
        if (!d->el || d->modal) continue;
        if (g_hudHidden && d->el->IsVisible()) d->el->Hide();
    }
}
} // namespace

void hideHud(bool on) { g_hudHiddenByApp = on; }

void overlay(const Overlay& o) {
    if (!g_ctx) return;
    bool hide = o.hideHud || g_hudHiddenByApp;
    bool idle = o.bars <= 0 && o.fade <= 0 && o.line.empty() && o.hint.empty();
    if (!g_overlayDoc && idle && !hide && !g_hudHidden) return;
    if (hide != g_hudHidden) {
        g_hudHidden = hide;
        if (!g_hudHidden)
            for (auto& [id, d] : g_docs) applyShow(*d);
    }
    if (!g_overlayDoc) {
        if (g_overlayFailed) return;
        fs::path file = g_data / "ui" / "cinematic.rml";
        g_overlayDoc = g_ctx->LoadDocumentFromMemory(withBase(readFile(file)), file.string());
        if (!g_overlayDoc) {
            g_overlayFailed = true;
            log::error("ui", "{} failed to load: no letterbox, fades or subtitles", file.string());
            return;
        }
        g_overlayDoc->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
        g_overlay = {};
    }
    auto el = [](const char* id) { return g_overlayDoc->GetElementById(id); };
    static uint32_t barsForH = 0;
    if (o.bars != g_overlay.bars || barsForH != g_pixelH) {
        barsForH = g_pixelH;
        float aspect = g_pixelH ? (float)g_pixelW / g_pixelH : 16.f / 9.f;
        float frac = std::max(0.f, (1.f - aspect / 2.39f) * 0.5f);
        std::string h = std::format("{:.1f}px", frac * o.bars * g_pixelH);
        if (auto* e = el("bar_top")) e->SetProperty("height", h);
        if (auto* e = el("bar_bottom")) e->SetProperty("height", h);
    }
    if (o.fade != g_overlay.fade || !(o.fadeColor == g_overlay.fadeColor))
        if (auto* e = el("fade"))
            e->SetProperty("background-color",
                           std::format("rgba({}, {}, {}, {})", (int)(std::clamp(o.fadeColor.x, 0.f, 1.f) * 255),
                                       (int)(std::clamp(o.fadeColor.y, 0.f, 1.f) * 255),
                                       (int)(std::clamp(o.fadeColor.z, 0.f, 1.f) * 255),
                                       (int)(std::clamp(o.fade, 0.f, 1.f) * 255)));
    if (o.line != g_overlay.line || o.who != g_overlay.who)
        if (auto* e = el("subtitle"))
            e->SetInnerRML(o.line.empty() ? ""
                           : o.who.empty() ? escapeRml(o.line)
                                           : "<span class=\"who\">" + escapeRml(o.who) + ":</span> " + escapeRml(o.line));
    if (o.hint != g_overlay.hint)
        if (auto* e = el("hint")) e->SetInnerRML(escapeRml(o.hint));
    g_overlay = o;
}

void shutdown() {
    if (!g_ctx) return;
    closeOverlay();
    for (auto& [id, d] : g_docs) detach(*d);
    g_ctx->Update();
    g_docs.clear();
    g_models.clear();
    Rml::Shutdown();
    g_ctx = nullptr;
    g_renderer = nullptr;
}

void resize(uint32_t w, uint32_t h) {
    g_pixelW = w, g_pixelH = h;
    if (!g_ctx || !w || !h) return;
    g_ctx->SetDimensions({(int)w, (int)h});
    setDensity();
}

void update(float dt) {
    if (!g_ctx) return;
    auto t0 = std::chrono::steady_clock::now();
    if (g_mapMade && g_world) { // terrain rebuilt (or first built): remake "#map"
        const TerrainData* t = g_world->terrain.get();
        if (t != g_mapTerrain || (t && t->revision != g_mapRevision)) {
            g_mapMade = false;
            Rml::ReleaseTextures();
        }
    } else if (g_mapWaiting && g_world && g_world->terrain) {
        g_mapWaiting = false;
        Rml::ReleaseTextures(); // images reload on the next render, "#map" now with terrain
    }
    applyHudHidden();
    g_ctx->Update();
    g_frame.vertices.clear();
    g_frame.indices.clear();
    g_frame.draws.clear();
    g_frame.transforms.clear();
    g_frame.gradients.clear();
    g_frame.width = g_pixelW, g_frame.height = g_pixelH;
    g_render.frame = &g_frame;
    g_render.transform = -1;
    g_ctx->Render();
    g_render.frame = nullptr;
    g_haveFrame = true;
    float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    g_ms = g_ms * 0.9f + ms * 0.1f;
}

const UiFrame* frame() { return g_haveFrame && !g_frame.empty() ? &g_frame : nullptr; }

bool onFileChanged(const fs::path& p) {
    if (!g_ctx) return false;
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    std::error_code ec;
    if (ext == ".rml") {
        for (auto& [id, d] : g_docs)
            if (fs::equivalent(d->file, p, ec)) {
                detach(*d);
                if (load(*d)) log::info("ui", "reloaded {}", d->path);
            }
        return true;
    }
    if (ext == ".rcss") { // reload whole documents: RmlUi's ReloadStyleSheet would drop the base stylesheet
        Rml::Factory::ClearStyleSheetCache();
        for (auto& [id, d] : g_docs) {
            detach(*d);
            load(*d);
        }
        log::info("ui", "styles reloaded ({})", p.filename().string());
        return true;
    }
    if (ext == ".ttf" || ext == ".otf") {
        loadFonts(p.parent_path(), false);
        return true;
    }
    if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga" || ext == ".bmp") Rml::ReleaseTextures();
    return false;
}

void reset() {
    if (!g_ctx) return;
    for (auto& [id, d] : g_docs) detach(*d);
    g_ctx->Update(); // unloads the closed documents, so their models can go
    g_docs.clear();
    for (auto& [name, m] : g_models) g_ctx->RemoveDataModel(name);
    g_models.clear();
}

// ---------------- input ----------------

namespace {
bool anyModal() {
    for (auto& [id, d] : g_docs)
        if (d->shown && d->modal && d->el) return true;
    return false;
}
} // namespace

bool modal() { return g_ctx && anyModal(); }
bool textInputActive() { return g_ctx && g_textInput; }

bool mouseMove(float x, float y, int mods) {
    if (!g_ctx) return false;
    return !g_ctx->ProcessMouseMove((int)x, (int)y, mods) || anyModal();
}
bool mouseButton(int button, bool down, int mods) {
    if (!g_ctx) return false;
    bool free = down ? g_ctx->ProcessMouseButtonDown(button, mods) : g_ctx->ProcessMouseButtonUp(button, mods);
    return !free || anyModal();
}
bool mouseWheel(float dy, int mods) {
    if (!g_ctx) return false;
    return !g_ctx->ProcessMouseWheel(Rml::Vector2f(0.f, dy), mods) || anyModal();
}
void mouseLeave() {
    if (g_ctx) g_ctx->ProcessMouseLeave();
}
bool key(const std::string& control, bool down, int mods) {
    if (!g_ctx || !(anyModal() || g_textInput)) return false;
    Rml::Input::KeyIdentifier k = keyFromControl(control);
    if (k != Rml::Input::KI_UNKNOWN) {
        if (down) g_ctx->ProcessKeyDown(k, mods);
        else g_ctx->ProcessKeyUp(k, mods);
    }
    return true;
}
bool text(const std::string& utf8) {
    if (!g_ctx || !g_textInput) return false;
    g_ctx->ProcessTextInput(utf8);
    return true;
}

// ---------------- scripts ----------------

std::string open(const std::string& path, const json& optsIn, uint32_t& id) {
    const json opts = optsIn.is_object() ? optsIn : json::object();
    if (!g_ctx) return "ui.open: the game UI is off (RmlUi failed to start; see logs)";
    fs::path file = g_project / path;
    std::error_code ec;
    for (auto& [did, d] : g_docs)
        if (fs::equivalent(d->file, file, ec)) {
            id = did;
            return opts.empty() ? "" : show(did, opts);
        }
    if (!fs::exists(file, ec))
        return "ui.open: " + path + " not found (paths are relative to the project, e.g. \"ui/hud.rml\")";
    auto d = std::make_unique<Doc>();
    d->id = g_nextDoc++;
    d->path = path;
    d->file = file;
    d->modal = opts.value("modal", false);
    d->input = opts.value("input", d->modal);
    d->shown = opts.value("show", true);
    if (!load(*d)) return "ui.open: " + path + " failed to load (the RML has an error: see logs)";
    id = d->id;
    g_docs[id] = std::move(d);
    return "";
}

std::string show(uint32_t id, const json& opts) {
    Doc* d = findDoc(id);
    if (!d) return "ui.show: no document " + std::to_string(id);
    if (opts.is_object()) {
        if (opts.contains("modal")) d->modal = opts["modal"].get<bool>();
        if (opts.contains("input")) d->input = opts["input"].get<bool>();
        else if (opts.contains("modal")) d->input = d->modal;
        d->shown = opts.value("show", true);
    } else {
        d->shown = true;
    }
    applyShow(*d);
    return "";
}

std::string hide(uint32_t id) {
    Doc* d = findDoc(id);
    if (!d) return "ui.hide: no document " + std::to_string(id);
    d->shown = false;
    applyShow(*d);
    return "";
}

std::string close(uint32_t id) {
    Doc* d = findDoc(id);
    if (!d) return "ui.close: no document " + std::to_string(id);
    detach(*d);
    g_docs.erase(id);
    return "";
}

std::string model(const std::string& name, const json& values, std::map<std::string, Callback> functions) {
    if (!g_ctx) return "ui.model: the game UI is off (see logs)";
    if (!values.is_object()) return "ui.model: values must be a table of names";
    auto it = g_models.find(name);
    if (it != g_models.end()) { // again (e.g. a script reload without reset): update in place
        it->second->functions = std::move(functions);
        return set(name, values);
    }
    Rml::DataModelConstructor c = g_ctx->CreateDataModel(name);
    if (!c) return "ui.model: cannot create '" + name + "'";
    auto m = std::make_unique<Model>();
    m->name = name;
    m->data = values;
    for (auto& [k, v] : m->data.items())
        if (v.is_object() && v.empty()) v = json::array(); // {} from Luau: an empty list until it fills
    m->functions = std::move(functions);
    Model* mp = m.get();
    for (auto& [k, v] : m->data.items()) c.BindCustomDataVariable(k, Rml::DataVariable(defFor(v), &v));
    for (auto& [fname, fn] : mp->functions) {
        c.BindEventCallback(fname, [mp, fname = fname](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList& args) {
            auto f = mp->functions.find(fname);
            if (f == mp->functions.end()) return;
            json a = json::array();
            for (const Rml::Variant& v : args) a.push_back(fromVariant(v));
            f->second(a);
        });
        mp->boundFunctions.insert(fname);
    }
    m->handle = c.GetModelHandle();
    g_models[name] = std::move(m);
    return "";
}

std::string set(const std::string& name, const json& values) {
    auto it = g_models.find(name);
    if (it == g_models.end()) return "ui.set: no model '" + name + "' (make it first with ui.model)";
    Model& m = *it->second;
    if (!values.is_object()) return "ui.set: values must be a table of names";
    for (auto [k, v] : values.items()) {
        json val = v.is_object() && v.empty() ? json::array() : json(v);
        auto cur = m.data.find(k);
        if (cur == m.data.end())
            return "ui.set: '" + k + "' isn't in model '" + name + "'; declare every value in ui.model first";
        if (defFor(*cur) != defFor(val))
            return "ui.set: '" + k + "' in model '" + name + "' is " + kindOf(*cur) + " and stays one (got " + kindOf(val) + ")";
        if (*cur == val) continue;
        *cur = val;
        m.handle.DirtyVariable(k);
    }
    return "";
}

json get(const std::string& name) {
    auto it = g_models.find(name);
    return it == g_models.end() ? json() : it->second->data;
}

std::string on(uint32_t id, const std::string& selector, const std::string& event, Callback fn) {
    Doc* d = findDoc(id);
    if (!d) return "ui.on: no document " + std::to_string(id);
    if (event.empty()) return "ui.on: name an event (click, change, keydown, mouseover, submit, ...)";
    auto l = std::make_unique<Listener>();
    l->selector = selector == "*" ? "" : selector;
    l->event = event;
    l->fn = std::move(fn);
    if (d->el) d->el->AddEventListener(event, l.get(), true);
    d->listeners.push_back(std::move(l));
    return "";
}

std::string element(uint32_t id, const std::string& selector, const json* set, json& out) {
    Doc* d = findDoc(id);
    if (!d) return "ui.element: no document " + std::to_string(id);
    if (!d->el) return "ui.element: " + d->path + " isn't loaded (it has an error: see logs)";
    Rml::Element* e = selector.empty() || selector == "body" ? d->el : d->el->QuerySelector(selector);
    if (!e) {
        out = nullptr;
        return "";
    }
    if (set) {
        if (set->contains("text")) {
            std::string t = (*set)["text"].is_string() ? (*set)["text"].get<std::string>() : (*set)["text"].dump();
            std::string esc;
            for (char c : t) esc += c == '<' ? "&lt;" : c == '>' ? "&gt;" : c == '&' ? "&amp;" : std::string(1, c);
            e->SetInnerRML(esc);
        }
        if (set->contains("rml")) e->SetInnerRML((*set)["rml"].get<std::string>());
        if (set->contains("class"))
            for (auto& [k, v] : (*set)["class"].items()) e->SetClass(k, v.get<bool>());
        if (set->contains("style"))
            for (auto& [k, v] : (*set)["style"].items()) {
                if (v.is_null()) e->RemoveProperty(k);
                else if (!e->SetProperty(k, v.is_string() ? v.get<std::string>() : v.dump()))
                    return "ui.element: style '" + k + "' = " + v.dump() + " isn't a valid RCSS property value";
            }
        if (set->contains("attr"))
            for (auto& [k, v] : (*set)["attr"].items()) {
                if (v.is_null()) e->RemoveAttribute(k);
                else e->SetAttribute(k, v.is_string() ? v.get<std::string>() : v.dump());
            }
        if (set->contains("value"))
            if (auto* fc = rmlui_dynamic_cast<Rml::ElementFormControl*>(e))
                fc->SetValue((*set)["value"].is_string() ? (*set)["value"].get<std::string>() : (*set)["value"].dump());
        if (set->value("focus", false)) e->Focus(true);
        if (set->value("click", false)) e->Click(); // runs click handlers and data-event-click, as a real click would
    }
    Rml::Vector2f pos = e->GetAbsoluteOffset(Rml::BoxArea::Border);
    Rml::Vector2f size = e->GetBox().GetSize(Rml::BoxArea::Border);
    out = {{"tag", e->GetTagName()}, {"text", e->GetInnerRML()}, {"visible", e->IsVisible(true)},
           {"x", pos.x}, {"y", pos.y}, {"width", size.x}, {"height", size.y}};
    if (!e->GetId().empty()) out["id"] = e->GetId();
    if (auto* fc = rmlui_dynamic_cast<Rml::ElementFormControl*>(e)) out["value"] = fc->GetValue();
    return "";
}

json state() {
    json s = {{"size", {g_pixelW, g_pixelH}}, {"dp", g_pixelH / 1080.f}, {"ms", g_ms}, {"modal", modal()}};
    json docs = json::array();
    for (auto& [id, d] : g_docs)
        docs.push_back({{"id", id}, {"path", d->path}, {"shown", d->shown}, {"modal", d->modal},
                        {"input", d->input}, {"loaded", d->el != nullptr}, {"listeners", d->listeners.size()}});
    s["documents"] = docs;
    json models = json::array();
    for (auto& [n, m] : g_models) models.push_back(n);
    s["models"] = models;
    if (g_ctx) {
        auto describe = [](Rml::Element* e) -> json {
            if (!e) return nullptr;
            return e->GetId().empty() ? e->GetTagName() : e->GetTagName() + "#" + e->GetId();
        };
        s["hover"] = describe(g_ctx->GetHoverElement());
        s["focus"] = describe(g_ctx->GetFocusElement());
    }
    s["draws"] = g_frame.draws.size();
    s["vertices"] = g_frame.vertices.size();
    s["fonts"] = g_fonts.size();
    return s;
}

json map() {
    MapInfo info;
    if (!g_world || !mapInfo(*g_world, kMapPixels, info)) return nullptr;
    return {{"x", info.x}, {"z", info.z}, {"size", info.size}, {"pixels", info.pixels}};
}

std::string status() {
    if (!g_ctx) return "ui: off (RmlUi failed to start)";
    if (g_docs.empty()) return "";
    int shown = 0;
    std::string names;
    for (auto& [id, d] : g_docs) {
        if (!d->shown || !d->el) continue;
        ++shown;
        names += (names.empty() ? "" : ", ") + fs::path(d->path).stem().string();
    }
    return std::format("ui {} document{} ({} shown{}{}), {} model{}{} | {} draws, {} vertices | {:.2f} ms", g_docs.size(),
                       g_docs.size() == 1 ? "" : "s", shown, names.empty() ? "" : ": ", names, g_models.size(),
                       g_models.size() == 1 ? "" : "s", modal() ? " | modal: the game gets no input" : "",
                       g_frame.draws.size(), g_frame.vertices.size(), g_ms);
}

} // namespace kairn::ui
