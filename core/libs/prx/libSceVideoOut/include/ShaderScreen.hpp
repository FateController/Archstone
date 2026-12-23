#ifndef CORE_LIBS_PRX_LIBSCEVIDEOOUT_INCLUDE_SHADERSCREEN_HPP
#define CORE_LIBS_PRX_LIBSCEVIDEOOUT_INCLUDE_SHADERSCREEN_HPP

#include <cstdint>

// Ecran de progression de la compilation des shaders (levier "shader-screen").
//
// La fenetre du jeu appartient a CE module : DisplayWindow cree, titree et detruit la
// fenetre SDL. Pendant la precompilation des pipelines, avant la premiere image reelle,
// la fenetre n'a rien a montrer (aucun flip, aucune image Vulkan). Ce fichier lui fait
// peindre l'avancement publie par libSceAgcDriver (qui recoit ShowPrecompileNotice et
// ShowManifestProgress du moteur) dans un bloc de memoire partagee NOMME.
//
// AUCUN symbole ne traverse la frontiere d'un PRX : chaque module porte sa propre copie
// du contrat (ce fichier cote VideoOut, ArchShim/src/ShaderScreenPublish.hpp cote
// AgcDriver) et le seul canal est le bloc nomme, cree par le publieur, ouvert ici en
// lecture seule. C'est le contournement "bloc de memoire partage nomme" : importer une
// fonction d'un autre PRX a coute une erreur 127 sur libSceVideoOut.prx.
//
// AUTOMATIQUE (defaut) : Enabled() rend true, le panneau s'affiche des que la precompilation
// publie un avancement et s'efface au premier flip, sans aucune action du joueur. APS5_SHADER_SCREEN=0
// (ou "shader-screen 0") le coupe : Enabled() rend false, AUCUN mapping n'est ouvert, aucune
// memoire n'est lue, rien n'est peint. Rien a afficher = un essai d'ouverture toutes les 200 ms,
// puis plus rien du tout (abandon definitif apres 180 s sans publication).

namespace VideoOut::ShaderScreen {

enum class Tick : std::uint32_t {
	Disabled,   // levier 0 : rien n'a ete lu ni peint
	Waiting,    // actif, aucune progression publiee pour l'instant
	Painted,    // une image a ete peinte (ou vient de l'etre)
	Finished,   // plus rien a peindre, le titre est rendu a la fenetre
};

// Levier relu une seule fois par processus : APS5_SHADER_SCREEN, sinon la ligne
// "shader-screen N" du fichier APS5_TUNE_FILE (le meme fichier que les autres leviers).
[[nodiscard]] bool Enabled();

// [panneau-stable] Vrai quand le panneau a termine de lui-meme : precompilation complete et
// stabilisee, phase de chargement ecoulee, fenetre enfant detruite. Le pilote s'en sert pour
// arreter d'appeler Update au lieu de conclure sur le premier flip.
[[nodiscard]] bool Finished();

// A appeler depuis la boucle de presentation, sur le fil SDL, TANT QU'AUCUN flip n'a ete
// demande. "sdlWindow" est un SDL_Window* (void* pour ne pas dependre de SDL ici).
Tick Update(void* sdlWindow);

// [panneau-jusquau-bout] Vrai quand les compteurs publies sont COMPLETS. VideoOut garde
// alors le panneau jusqu'a la fin reelle de la preparation au lieu de le detruire a la
// premiere image du guest (le panneau se figeait a 3 % et le jeu apparaissait).
[[nodiscard]] bool Complete();

// [panneau-premiere-image] A appeler a chaque flip du guest : tant qu'aucune vraie image n'est
// arrivee, le panneau reste peint et anime (balayage) au lieu de laisser des pixels figes.
void NoteFlip();

// A appeler au premier flip : efface le panneau et rend son titre a la fenetre.
void Stop(void* sdlWindow);

// [fps-ecran] Rythme reel des presents, pousse par le pilote une fois par seconde.
void SetFps(float fps, float frameMs);
void PushFrame();   // [fps-longshot] un present, pour le 1% low

}

#endif
