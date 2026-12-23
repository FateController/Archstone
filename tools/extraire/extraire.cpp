// extraire.exe : ouvre une copie de jeu rangee dans un seul fichier et l'ecrit en dossier normal. Le fichier d'origine n'est que lu.
//   extraire l <fichier>            liste : « F <octets> <chemin> » ou « D 0 <chemin> », precedee de « # image <type> »
//   extraire x <fichier> <dossier>  ecrit tout ; « #progress <fait> <total> » au fil de l'eau
// Formats : .zar (ZArchive) ; faux paquets .pkg, images .ffpfsc .ffpfs .ffpkg .exfat (coeur de far-ps5pkg, danzig666, GPL-2.0-or-later).
// Codes : 0 reussi, 1 erreur, 2 mauvais usage. Un paquet protege par Sony est refuse par le lecteur, et c'est voulu.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "image.h"
#include "common.h"
#include "filesource.h"
#include "zarchive/zarchivereader.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>
namespace fs = std::filesystem;
struct Entree { bool dossier; unsigned long long taille; std::string chemin; std::function<void(unsigned long long, void*, size_t)> lire; };
static std::wstring W(const std::string& s) { const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0); std::wstring w(n, 0); MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n); return w; }
static std::string U(const std::wstring& w) { const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr); std::string s(n, 0); WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr); return s; }
// un nom venu du fichier ne doit jamais ecrire hors du dossier choisi
static std::string Sur(std::string p) {
    std::replace(p.begin(), p.end(), '\\', '/');
    while (!p.empty() && p.front() == '/') p.erase(p.begin());
    while (!p.empty() && p.back() == '/') p.pop_back();
    for (size_t a = 0; a <= p.size();) {
        size_t b = p.find('/', a); if (b == std::string::npos) b = p.size();
        const std::string m = p.substr(a, b - a);
        if (!p.empty() && (m.empty() || m == "." || m == ".." || m.back() == '.' || m.back() == ' ')) throw std::runtime_error("nom refuse dans l'archive : " + p);
        a = b + 1;
    }
    for (const unsigned char c: p) if (c < 32 || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') throw std::runtime_error("nom refuse dans l'archive : " + p);
    return p;
}
static void Zar(const std::shared_ptr<ZArchiveReader>& z, const std::string& dir, std::vector<Entree>& out) {
    const auto h = z->LookUp(dir, false, true);
    if (h == ZARCHIVE_INVALID_NODE) throw std::runtime_error("dossier illisible dans le .zar : " + dir);
    for (uint32_t i = 0, n = z->GetDirEntryCount(h); i < n; i++) {
        ZArchiveReader::DirEntry e {};
        if (!z->GetDirEntry(h, i, e)) throw std::runtime_error("entree illisible dans le .zar");
        const std::string p = dir.empty() ? std::string(e.name) : dir + "/" + std::string(e.name);
        if (e.isDirectory) { out.push_back({true, 0, Sur(p), {}}); Zar(z, p, out); continue; }
        const auto f = z->LookUp(p, true, false);
        if (f == ZARCHIVE_INVALID_NODE) throw std::runtime_error("fichier illisible dans le .zar : " + p);
        out.push_back({false, z->GetFileSize(f), Sur(p), [z, f, p](unsigned long long o, void* b, size_t n2) { if (z->ReadFromFile(f, o, n2, b) != n2) throw std::runtime_error("bloc abime dans le .zar : " + p); }});
    }
}
static std::vector<Entree> Ouvrir(const std::wstring& chemin, std::string& type) {
    std::vector<Entree> out;
    std::wstring ext = fs::path(chemin).extension().wstring(); for (auto& c: ext) c = (wchar_t)towlower(c);
    if (std::shared_ptr<ZArchiveReader> z {ext == L".zar" ? ZArchiveReader::OpenFromFile(fs::path(chemin)) : nullptr}) { type = "zar"; Zar(z, "", out); return out; }
    if (ext == L".zar") throw std::runtime_error("ce .zar est illisible ou incomplet");
    ps5::ImageKind k = ps5::ImageKind::Pkg;
    std::shared_ptr<ps5::Volume> v = ps5::open_image(std::make_shared<ps5::FileSource>(U(chemin)), &k);
    type = ps5::image_kind_name(k);
    const auto& es = v->entries();
    for (size_t i = 0; i < es.size(); i++) {
        const std::string p = Sur(U(es[i].path)); if (p.empty()) continue;
        if (es[i].dir) { out.push_back({true, 0, p, {}}); continue; }
        auto src = std::make_shared<decltype(v->open(i))>();
        out.push_back({false, es[i].size, p, [v, i, src](unsigned long long o, void* b, size_t n) { if (!*src) *src = v->open(i); (*src)->read(o, b, n); if (o + n >= (*src)->size()) *src = nullptr; }});
    }
    return out;
}
int wmain(int argc, wchar_t** argv) {
    const std::wstring c = argc > 1 ? argv[1] : L"";
    if (!((c == L"l" && argc == 3) || (c == L"x" && argc == 4))) { fprintf(stderr, "usage : extraire l <fichier> | extraire x <fichier> <dossier>\n"); return 2; }
    try {
        std::string type; auto es = Ouvrir(argv[2], type);
        printf("# image %s\n", type.c_str());
        if (c == L"l") { for (const auto& e: es) printf("%c %llu %s\n", e.dossier ? 'D' : 'F', e.taille, e.chemin.c_str()); return 0; }
        const std::wstring racine = L"\\\\?\\" + fs::absolute(argv[3]).make_preferred().wstring();   // chemins longs permis
        const auto cible = [&](const std::string& p) { std::wstring w = W(p); std::replace(w.begin(), w.end(), L'/', L'\\'); return fs::path(racine + L"\\" + w); };
        unsigned long long total = 0, fait = 0; for (const auto& e: es) total += e.taille;
        std::vector<char> tampon(16u << 20); unsigned long long dit = GetTickCount64(); printf("#progress 0 %llu\n", total); fflush(stdout);
        fs::create_directories(fs::absolute(argv[3]));
        for (const auto& e: es) {
            const auto t = cible(e.chemin);
            if (e.dossier) { fs::create_directories(t); continue; }
            fs::create_directories(t.parent_path());
            HANDLE h = CreateFileW(t.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) throw std::runtime_error("ecriture impossible : " + e.chemin);
            for (unsigned long long o = 0; o < e.taille;) {
                const size_t n = (size_t)std::min<unsigned long long>(tampon.size(), e.taille - o); DWORD w = 0;
                try { e.lire(o, tampon.data(), n); } catch (...) { CloseHandle(h); throw; }
                if (!WriteFile(h, tampon.data(), (DWORD)n, &w, nullptr) || w != n) { const DWORD er = GetLastError(); CloseHandle(h); throw std::runtime_error(er == ERROR_DISK_FULL ? "disque plein" : "ecriture impossible : " + e.chemin); }
                o += n; fait += n;
                if (GetTickCount64() - dit > 200) { dit = GetTickCount64(); printf("#progress %llu %llu\n", fait, total); fflush(stdout); }
            }
            CloseHandle(h);
        }
        printf("#progress %llu %llu\n#fini %zu\n", fait, total, es.size()); return 0;
    } catch (const std::exception& e) { fprintf(stderr, "erreur : %s\n", e.what()); return 1; }
}
