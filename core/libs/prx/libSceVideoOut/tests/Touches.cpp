// [touches-f1] g++ -std=c++20 -I../src Touches.cpp && ./a.out
#include "Touches.hpp"
#include <cstdio>
#include <set>
using namespace Touches;
static int mal = 0;
#define VRAI(x) do { if (!(x)) { std::printf("ECHEC ligne %d : %s\n", __LINE__, #x); mal++; } } while (0)
static std::string cles(const Etat& e, const char* id) { const auto& c = e.cles[size_t(action(id))]; return c[0] + "|" + c[1]; }
int main() {
	Etat e = origine();
	VRAI(lire("").cles == e.cles && lire(ecrire(e)).cles == e.cles && lire(ecrire(e)).boutons == e.boutons);
	VRAI(ecrire(e).find("SDLBUTTON") == std::string::npos);
	// touche libre
	VRAI(poserCle(e, action("R1"), 0, "KEY:V", false).issue == Issue::Pose && cles(e, "R1") == "KEY:V|KEY:Left Alt");
	// deja prise : rien ne bouge avant la confirmation, puis echange
	Etat a = e; auto r = poserCle(e, action("R1"), 0, "KEY:Q", false);
	VRAI(r.issue == Issue::Prise && r.autre == action("L1") && r.echange && e.cles == a.cles);
	VRAI(poserCle(e, action("R1"), 0, "KEY:Q", true).issue == Issue::Pose && cles(e, "R1") == "KEY:Q|KEY:Left Alt" && cles(e, "L1") == "KEY:V|");
	// case vide : l'autre garde sa deuxieme touche, ou refus si c'etait la seule
	VRAI(poserCle(e, action("Circle"), 1, "KEY:Return", true).issue == Issue::Pose && cles(e, "Cross") == "KEY:Space|" && cles(e, "Circle") == "KEY:C|KEY:Return");
	a = e; VRAI(poserCle(e, action("Circle"), 0, "KEY:Return", true).issue == Issue::Pose && cles(e, "Circle") == "KEY:Return|KEY:C");
	VRAI(poserCle(e, action("Square"), 1, "KEY:W", true).issue == Issue::Refus);
	// la molette ne part jamais sur un deplacement : le moteur refuserait tout le fichier
	VRAI(poserCle(e, action("Up"), 1, "KEY:W", true).issue == Issue::Refus && cles(e, "Up") == "KEY:Up|WHEEL:UP");
	// manette : echange confirme, aucun bouton perdu ni double
	a = e; r = poserBouton(e, action("R1"), "righttrigger", false); VRAI(r.issue == Issue::Prise && r.autre == action("R2") && e.boutons == a.boutons);
	VRAI(poserBouton(e, action("R1"), "righttrigger", true).issue == Issue::Pose && e.boutons[size_t(action("R2"))] == "rightshoulder");
	std::set<std::string> s; int n = 0; for (auto& b : e.boutons) if (!b.empty()) { s.insert(b); n++; } VRAI(n == 14 && s.size() == 14);
	// aller et retour, avec les lignes du joueur et la touche ";"
	e.autres = {"LeftStickDeadzone = 12", "SDLBUTTON:back = Options"}; VRAI(poserCle(e, action("L3"), 1, "KEY:;", false).issue == Issue::Pose);
	const Etat l = lire(ecrire(e)); VRAI(l.cles == e.cles && l.boutons == e.boutons && l.autres == e.autres);
	VRAI(lire("SDLBUTTON:a = Circle\r\n").boutons == origine().boutons);   // deux actions sur "a" : d'origine
	std::printf(mal ? "%d ECHECS\n" : "tout passe\n", mal); return mal;
}
