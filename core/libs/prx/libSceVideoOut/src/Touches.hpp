// [touches-f1] (Claude, 27/12) Les touches du joueur, vues par la page Commandes de F1. Meme fichier et memes regles que le lanceur
// (lanceur/ui/touches.js) : deux touches de clavier ou de souris par action, un bouton de manette par action. Aucun appel a Windows ni a
// SDL ici : essaye seul par tests/Touches.cpp.
#pragma once
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace Touches {

struct Action {
	const char* id;      // nom dans touches.ini (InputMapping.cpp)
	const char* nom;     // libelle, cle de MenuI18n
	const char* bouton;  // bouton de la manette d'origine (nom SDL), nullptr : ne se change pas
	const char* d1;
	const char* d2;
	bool        molette; // la molette ne peut faire qu'un appui bref
};

inline constexpr std::array<Action, 22> kActions{{
	{"LeftStickUp", "Avancer", nullptr, "KEY:W", "", false}, {"LeftStickDown", "Reculer", nullptr, "KEY:S", "", false},
	{"LeftStickLeft", "Aller à gauche", nullptr, "KEY:A", "", false}, {"LeftStickRight", "Aller à droite", nullptr, "KEY:D", "", false},
	{"Cross", "Agir, valider", "a", "KEY:Space", "KEY:Return", true}, {"Circle", "Rouler, courir, retour", "b", "KEY:C", "", true},
	{"R1", "Attaque", "rightshoulder", "KEY:E", "KEY:Left Alt", true}, {"R2", "Attaque forte", "righttrigger", "MOUSE:RIGHT", "", true},
	{"L1", "Garde", "leftshoulder", "KEY:Q", "", true}, {"L2", "Parade, main gauche", "lefttrigger", "KEY:R", "MOUSE:X1", true},
	{"Square", "Utiliser l’objet", "x", "MOUSE:LEFT", "", true}, {"Triangle", "Arme à deux mains", "y", "KEY:I", "", true},
	{"R3", "Verrouiller la cible", "rightstick", "MOUSE:MIDDLE", "KEY:Left Ctrl", true}, {"L3", "Bouton L3", "leftstick", "KEY:Left Shift", "KEY:Right Shift", true},
	{"Up", "Sort suivant", "dpup", "KEY:Up", "WHEEL:UP", true}, {"Down", "Objet suivant", "dpdown", "KEY:Down", "WHEEL:DOWN", true},
	{"Left", "Arme de gauche", "dpleft", "KEY:Left", "", true}, {"Right", "Arme de droite", "dpright", "KEY:Right", "", true},
	{"Options", "Menu", nullptr, "KEY:Escape", "", true}, {"TouchLeft", "Pavé tactile, gauche", nullptr, "KEY:Backspace", "", false},
	{"TouchRight", "Pavé tactile, droite", nullptr, "KEY:Tab", "", false}, {"ToggleMouse", "Caméra à la souris", nullptr, "KEY:F7", "", false},
}};
inline constexpr int kNombre = static_cast<int>(kActions.size());

struct Etat {
	std::array<std::array<std::string, 2>, kActions.size()> cles;
	std::array<std::string, kActions.size()> boutons;
	std::vector<std::string> autres;   // lignes du joueur qu'on ne connait pas (zones mortes, etc.) : rendues telles quelles
};

inline void clesOrigine(Etat& e) { for (std::size_t i = 0; i < kActions.size(); i++) e.cles[i] = {kActions[i].d1, kActions[i].d2}; }
inline void boutonsOrigine(Etat& e) { for (std::size_t i = 0; i < kActions.size(); i++) e.boutons[i] = kActions[i].bouton != nullptr ? kActions[i].bouton : ""; }
inline Etat origine() { Etat e; clesOrigine(e); boutonsOrigine(e); return e; }

// le lecteur du fichier prend un " #" ou un " ;" pour un commentaire (touche rare "Keypad #")
inline bool ecrivable(std::string_view cle) { return cle.find(" #") == std::string_view::npos && cle.find(" ;") == std::string_view::npos; }
inline int action(std::string_view id) {
	for (int i = 0; i < kNombre; i++) if (id == kActions[static_cast<std::size_t>(i)].id) return i;
	return -1;
}
inline bool boutonConnu(std::string_view b) {
	for (const auto& a : kActions) if (a.bouton != nullptr && b == a.bouton) return true;
	return false;
}
inline std::string_view rogner(std::string_view s) {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
	return s;
}

inline Etat lire(std::string_view texte) {
	Etat e = origine();
	std::array<bool, kActions.size()> vu{};
	if (texte.substr(0, 3) == "\xEF\xBB\xBF") texte.remove_prefix(3);
	while (!texte.empty()) {
		const auto fin = texte.find('\n');
		const auto l = rogner(texte.substr(0, fin));
		texte = fin == std::string_view::npos ? std::string_view{} : texte.substr(fin + 1);
		if (l.empty() || l.front() == '#' || l.front() == ';') continue;
		const auto egal = l.find('=');
		if (egal == std::string_view::npos) continue;   // le moteur refuserait tout le fichier
		const auto nom = rogner(l.substr(0, egal)), val = rogner(l.substr(egal + 1));
		const int a = action(nom);
		if (a >= 0 && (val.substr(0, 4) == "KEY:" || val.substr(0, 6) == "MOUSE:" || val.substr(0, 6) == "WHEEL:")) {
			auto& c = e.cles[static_cast<std::size_t>(a)];
			if (!vu[static_cast<std::size_t>(a)]) { vu[static_cast<std::size_t>(a)] = true; c = {}; }
			if (c[0].empty()) c[0] = val; else if (c[1].empty()) c[1] = val;
			continue;
		}
		if (nom.substr(0, 10) == "SDLBUTTON:") {
			const auto b = rogner(nom.substr(10));
			const int  v = action(val);
			if (boutonConnu(b) && v >= 0 && kActions[static_cast<std::size_t>(v)].bouton != nullptr) { e.boutons[static_cast<std::size_t>(v)] = b; continue; }
		}
		e.autres.emplace_back(l);
	}
	for (std::size_t i = 0; i < kActions.size(); i++)   // fichier fait a la main avec deux fois le meme bouton : ceux d'origine
		for (std::size_t j = i + 1; j < kActions.size(); j++)
			if (!e.boutons[i].empty() && e.boutons[i] == e.boutons[j]) { boutonsOrigine(e); return e; }
	return e;
}

inline std::string ecrire(const Etat& e) {
	std::string t = "# Archstone : touches du joueur (F1 > Commandes, ou Parametres > Clavier et souris).\r\n# Made by Archstone (F1 > Controls, or Settings > Keyboard and mouse).\r\n";
	for (std::size_t i = 0; i < kActions.size(); i++)
		for (const auto& c : e.cles[i]) if (!c.empty()) t += std::string(kActions[i].id) + " = " + c + "\r\n";
	const Etat o = origine();
	if (e.boutons != o.boutons)
		for (std::size_t i = 0; i < kActions.size(); i++) if (!e.boutons[i].empty()) t += "SDLBUTTON:" + e.boutons[i] + " = " + kActions[i].id + "\r\n";
	for (const auto& l : e.autres) t += l + "\r\n";
	return t;
}

enum class Issue { Pose, Pareil, Prise, Refus };   // Prise : deja ailleurs, a confirmer. Refus : l'autre action n'aurait plus rien
struct Resultat { Issue issue; int autre = -1; bool echange = false; };

inline Resultat poserCle(Etat& e, int a, int place, const std::string& cle, bool confirme) {
	auto& moi = e.cles[static_cast<std::size_t>(a)];
	const std::string vieux = moi[static_cast<std::size_t>(place)];
	if (vieux == cle) return {Issue::Pareil};
	if (moi[static_cast<std::size_t>(1 - place)] == cle) { std::swap(moi[0], moi[1]); if (moi[0].empty()) std::swap(moi[0], moi[1]); return {Issue::Pose}; }
	for (int i = 0; i < kNombre; i++) {
		if (i == a) continue;
		auto& c = e.cles[static_cast<std::size_t>(i)];
		const int p = c[0] == cle ? 0 : c[1] == cle ? 1 : -1;
		if (p < 0) continue;
		const bool seule = c[static_cast<std::size_t>(1 - p)].empty();
		const bool peut  = !vieux.empty() && (kActions[static_cast<std::size_t>(i)].molette || vieux.substr(0, 6) != "WHEEL:");
		if (!peut && seule) return {Issue::Refus, i};
		if (!confirme) return {Issue::Prise, i, peut};
		c[static_cast<std::size_t>(p)] = peut ? vieux : std::string{};
		if (c[0].empty()) std::swap(c[0], c[1]);
		moi[static_cast<std::size_t>(place)] = cle;
		if (moi[0].empty()) std::swap(moi[0], moi[1]);
		return {Issue::Pose, i, peut};
	}
	moi[static_cast<std::size_t>(place)] = cle;
	if (moi[0].empty()) std::swap(moi[0], moi[1]);
	return {Issue::Pose};
}

inline Resultat poserBouton(Etat& e, int a, const std::string& bouton, bool confirme) {
	auto& moi = e.boutons[static_cast<std::size_t>(a)];
	if (moi == bouton) return {Issue::Pareil};
	for (int i = 0; i < kNombre; i++) {
		if (i == a || e.boutons[static_cast<std::size_t>(i)] != bouton) continue;
		if (!confirme) return {Issue::Prise, i, true};
		std::swap(moi, e.boutons[static_cast<std::size_t>(i)]);
		return {Issue::Pose, i, true};
	}
	moi = bouton;
	return {Issue::Pose};
}

} // namespace Touches
