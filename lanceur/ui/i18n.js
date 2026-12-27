/* ============================================================================
   Archstone v2.2 - ui/i18n.js

   Dictionnaire de libelles FR -> EN et application immediate.

   Principe : chaque noeud texte du launcher est traduit sur place. La version
   francaise d'origine est conservee dans une WeakMap, donc revenir au francais
   restaure exactement le texte de la maquette (aucune perte, aucun rechargement,
   aucun redemarrage). Les attributs visibles (title, aria-label, placeholder)
   sont traites de la meme facon.

   Le dictionnaire couvre les sept ecrans et les boites de dialogue du pont.
   Les messages renvoyes par l'hote sont composes par bridge.js a partir de
   donnees structurees (fichier, variable, valeur), pas recopies d'ici.
   ========================================================================= */
(function () {
  'use strict';

  var DICT = {
    "Plus d’images": "More frames",
    "Équilibré": "Balanced",
    "Conseillé": "Recommended",
    "Performance": "Performance",
    "Passer les logos et la cinématique d’intro": "Skip intro logos & cinematic",
    "Qualité": "Quality",
    "Plus de détails": "More detail",
    "{g} reconnue, DLSS disponible": "{g} detected, DLSS available",
    "{g} reconnue, FSR disponible": "{g} detected, FSR available",
    "Carte graphique non reconnue": "Graphics card not recognised",
    "DLSS (cartes RTX) et FSR (toutes les cartes) calculent une image plus petite puis l’agrandissent : plus d’images par seconde. Natif calcule toute l’image.": "DLSS (RTX cards) and FSR (all cards) compute a smaller picture then enlarge it: more frames per second. Native computes the whole picture.",
    "Ajoute des images calculées entre celles du jeu : plus fluide, un peu moins réactif. En jeu, F2 l’allume ou la coupe.": "Adds computed frames between the game’s own: smoother, slightly less responsive. In game, F2 turns it on or off.",
    "Assombrit doucement les coins.": "Gently darkens corners.",
    "Auto suit la résolution 3D. Très nette va jusqu’au maximum conseillé par NVIDIA et AMD.": "Auto follows the 3D resolution. Very sharp goes up to the maximum advised by NVIDIA and AMD.",
    "Très nette": "Very sharp",
    "Nette": "Sharp",
    "Douce": "Soft",
    "Très douce": "Very soft",
    "Bas": "Low",
    "Moyen": "Medium",
    "Complet": "Full",
    "Élevé": "High",
    "Ultra": "Ultra",
    "Personnalisé": "Custom",
    "Préréglage": "Preset",
    "Cinématique": "Cinematic",
    "Haute": "High",
    "Moyenne": "Medium",
    "Max": "Max",
    "Recommandé": "Recommended",
    "En bas à droite": "Bottom right",
    "En bas à gauche": "Bottom left",
    "En haut à droite": "Top right",
    "En haut à gauche": "Top left",
    "FSR AA natif (100 %, 1440p)": "FSR Native AA (100%, 1440p)",
    "Qualité (67 %, 960p)": "Quality (67%, 960p)",
    "Équilibré (58 %, 835p)": "Balanced (58%, 835p)",
    "Équilibré (59 %, 847p)": "Balanced (59%, 847p)",
    "Ultra performance (33 %, 480p)": "Ultra Performance (33%, 480p)",
    "Performance (50 %, 720p)": "Performance (50%, 720p)",
    "DLAA (100 %, 1440p)": "DLAA (100%, 1440p)",
    "Ultra qualité (77 %, 1108p)": "Ultra Quality (77%, 1108p)",
    "Filtrage anisotrope": "Anisotropic filtering",
    "Finesse des textures": "Texture sharpness",
    "Flou de mouvement": "Motion blur",
    "Fréquence et écran": "Frame rate and display",
    "Garde les sols et les murs nets au loin.": "Keeps floors and walls sharp in the distance.",
    "La taille à laquelle le jeu calcule son image. 67 % est le mode Qualité, 50 % le mode Performance. Les autres tailles donnent un mode Personnalisé.": "The size at which the game computes its picture. 67% is Quality mode, 50% is Performance mode. Other sizes give a Custom mode.",
    "Le coin de l’écran où le compteur s’affiche.": "The corner of the screen where the counter appears.",
    "Max (PS5)": "Max (PS5)",
"Haute (8 Go)": "High (8 GB)",
"Moyenne (6 Go)": "Medium (6 GB)",
"Basse (4 Go)": "Low (4 GB)",
"Réduit vraiment la VRAM des textures (comme Resident Evil) : Moyenne économise ~3,8 Go, Basse ~4 Go. Prend effet au redémarrage.": "Genuinely reduces texture VRAM (like Resident Evil): Medium saves ~3.8 GB, Low ~4 GB. Takes effect on restart.",
"Max est le détail d’origine. Haute et Moyenne adoucissent les surfaces proches, sans libérer de mémoire pour l’instant.": "Max is the original detail. High and Medium soften close surfaces, without freeing memory for now.",
    "Le flou quand la caméra bouge.": "The blur when the camera moves.",
    "Le relief des sols et des murs. PS5 est le réglage d’origine.": "The relief of floors and walls. PS5 is the original setting.",
    "Les ombres des lampes et des flammes. Moyen les calcule moins souvent et rend le jeu plus fluide. Sans elles, la lumière peut traverser les murs.": "Shadows from lamps and flames. Medium updates them less often and makes the game smoother. Without them, light can pass through walls.",
    "Les petites ombres sous les objets.": "The small shadows under objects.",
    "Lumière et relief": "Light and relief",
    "Mode DLSS": "DLSS mode",
    "Mode FSR": "FSR mode",
    "Modèle DLSS": "DLSS model",
    "Multiplicateur": "Multiplier",
    "Netteté FSR": "FSR sharpness",
    "Ombrage ambiant": "Ambient shading",
    "Ombres de contact": "Contact shadows",
    "Ombres des lumières": "Light shadows",
    "Performance donne plus d’images par seconde. DLAA donne l’image la plus nette. Le pourcentage compare la taille calculée à celle de l’écran.": "Performance gives more frames per second. DLAA gives the sharpest picture. The percentage compares the computed size with your screen.",
    "Performance donne plus d’images par seconde. FSR AA natif donne l’image la plus nette. Le pourcentage compare la taille calculée à celle de l’écran.": "Performance gives more frames per second. FSR Native AA gives the sharpest picture. The percentage compares the computed size with your screen.",
    "Position du compteur": "Counter position",
    "Qualité des textures": "Texture quality",
    "Recommandé suit NVIDIA. K convient presque partout. L et M sont plus lourds.": "Recommended follows NVIDIA. K suits almost everything. L and M are heavier.",
    "Relief (tessellation)": "Relief (tessellation)",
    "Renforce les contours avec FSR.": "Strengthens edges with FSR.",
    "Règle le relief et les ombres d’un coup. Élevé est le jeu d’origine, Ultra correspond à la PS5 Pro. Chaque ligne reste modifiable.": "Sets relief and shadows at once. High is the original game, Ultra matches the PS5 Pro. Every row can still be changed.",
    "Réglage du jeu": "Game setting",
    "Résolution 3D": "3D resolution",
    "Technologie": "Technology",
    "x2 ajoute une image entre deux vraies, x4 en ajoute trois. Plus il est grand, plus le jeu lui-même ralentit. FSR s’arrête à x2, DLSS va jusqu’à x6 sur une carte RTX 50.": "x2 adds one frame between two real ones, x4 adds three. The higher it is, the more the game itself slows down. FSR stops at x2, DLSS goes up to x6 on an RTX 50 card.",
    "FSR AA natif": "FSR Native AA",
    "Résolution de sortie": "Output resolution",
    "La taille de l’image finale. Automatique suit ton écran. Plus petit aide les petites cartes graphiques.": "The size of the final picture. Automatic follows your screen. Smaller helps small graphics cards.",
    "Automatique": "Automatic",
    "écran": "screen",
    "effets réduits": "reduced effects",
    "effets moyens": "medium effects",
    "effets du jeu d’origine": "original game effects",
    "Réglages personnalisés": "Custom settings",
    "Plein écran sans bordure": "Borderless full screen",
    "Sans bordure occupe tout l’écran et garde un Alt+Tab rapide. En jeu, F11 passe de l’un à l’autre.": "Borderless fills the whole screen and keeps Alt+Tab fast. In game, F11 switches between the two.",
    "La taille à laquelle le jeu calcule son image. Plus petit donne plus d’images par seconde.": "The size at which the game computes its picture. Smaller gives more frames per second.",
    "Selon le mode": "Set by the mode",
    "Une étape manque avant de jouer.": "One step is missing before you can play.",
    "Votre jeu est prêt.": "Your game is ready.",
    "Aide": "Help", "Ouvre les réglages pendant le jeu": "Opens the settings while playing",
    "Allume ou coupe la génération d’images": "Turns frame generation on or off",
    "Passe du plein écran à la fenêtre": "Switches between full screen and window",
    "Ouvrir le Lisez-moi": "Open the Readme", "Ouverture du jeu": "Starting the game",
    "Copie du jeu": "Game copy", "Voir ou changer": "View or change",
    "Le dossier de votre jeu, sa vérification et la fabrication de la version PC.": "Your game folder, its check and the PC build.",
    "Aucune copie du jeu : choisissez son dossier dans Paramètres, Copie du jeu.": "No game copy: choose its folder in Settings, Game copy.",
    "Enregistré. Appliqué au prochain lancement.": "Saved. Applied at the next launch.",
    "À propos": "About",
    "Image": "Picture",
    "Mise à l’échelle": "Upscaling",
    "Natif calcule toute l’image. DLSS (cartes RTX) et FSR (toutes les cartes) calculent plus petit puis agrandissent : plus d’images par seconde.": "Native renders the whole picture. DLSS (RTX cards) and FSR (all cards) render smaller, then upscale: more frames per second.",
    "Natif (TAA)": "Native (TAA)",
    "Performance donne plus d’images par seconde. Natif donne l’image la plus nette.": "Performance gives more frames per second. Native gives the sharpest picture.",
    "Natif": "Native",
    "Ultra qualité": "Ultra Quality",
    "Ultra performance": "Ultra Performance",
    "Génération d’images": "Frame generation",
    "Ajoute des images calculées entre celles du jeu : plus fluide, un peu moins réactif. DLSS x3 à x6 demande une carte RTX 50.": "Adds computed frames between the game’s own: smoother, slightly less responsive. DLSS x3 to x6 needs an RTX 50 card.",
    "Limite d’images": "Frame limit",
    "Aucune": "None",
    "Une limite rend le rythme plus régulier et fait moins chauffer le PC.": "A limit makes the pace steadier and keeps the PC cooler.",
    "Écran": "Display",
    "Mode d’affichage": "Display mode",
    "Plein écran": "Full screen",
    "Fenêtré": "Windowed",
    "Plein écran occupe tout l’écran, sans bordure. En jeu, F11 passe de l’un à l’autre.": "Full screen fills the display, with no border. In game, F11 switches between the two.",
    "Synchronisation verticale": "Vertical sync",
    "Sans déchirure donne une image complète et une faible latence. Désactivée donne la latence la plus basse.": "Tear-free gives a complete picture and low latency. Off gives the lowest latency.",
    "Désactivée": "Off",
    "Sans déchirure": "Tear-free",
    "Activée": "On",
    "Compteur d’images": "Frame counter",
    "Affiche les images par seconde dans le jeu.": "Shows frames per second in the game.",
    "Désactivé": "Off",
    "Temps de trame": "Frame time",
    "Graphique": "Graph",
    "Détail": "Detail",
    "Copie de sécurité": "Backup",
    "Crée une archive datée de vos sauvegardes. Une copie est aussi faite avant chaque lancement.": "Creates a dated archive of your saves. A copy is also made before each launch.",
    "Dossier des sauvegardes": "Save folder",
    "Ouvrir": "Open",
    "Ouvre le dossier où le jeu garde vos parties.": "Opens the folder where the game keeps your saves.",
    "Lanceur": "Launcher",
    "Langue": "Language",
    "Langue d’Archstone. Appliquée tout de suite.": "Archstone’s language. Applied right away.",
    "Manette": "Controller",
    "Ouvre le test de manette de Windows.": "Opens the Windows controller test.",
    "Compare vos fichiers avec la version attendue. Rien n’est modifié.": "Compares your files with the expected version. Nothing is changed.",
    "Cache de shaders": "Shader cache",
    "À utiliser si l’image a un défaut après une mise à jour. Le prochain lancement sera plus long.": "Use it if the picture has a defect after an update. The next launch will take longer.",
    "Avancé": "Advanced",
    "Journal et mesures du dernier lancement.": "Log and measurements of the last launch.",
    "Ces choix servent au prochain lancement. En jeu, la touche F1 ouvre les mêmes réglages, et bien d’autres.": "These choices apply at the next launch. In game, the F1 key opens the same settings, and many more.",
    "Précédent": "Previous",
    "Suivant": "Next",
    "Jeu installé": "Installed game",
    "Sauvegardes": "Saves",
    "Affiche les images par seconde dans la fenêtre du jeu. En jeu, F1 change le niveau de détail. Prend effet au prochain lancement.": "Shows frames per second inside the game window. In game, F1 changes the detail level. Takes effect on the next launch.",
    "Où et comment la fenêtre du jeu apparaît. Les changements prennent effet au prochain lancement.": "Where and how the game window appears. Changes take effect on the next launch.",
    "Fenêtré garde une fenêtre avec sa bordure. Sans bordure occupe tout l'écran. En jeu, F11 passe de l'un à l'autre.": "Windowed keeps a window with its border. Borderless fills the whole screen. In game, F11 switches between them.",
    "Nombre maximum d'images par seconde. « Illimitée » : aucune limite.": "Maximum number of frames per second. \"Unlimited\" means no cap.",
    "Réglages avancés du moteur. La valeur affichée est celle appliquée aujourd'hui ; 0 laisse le moteur à son défaut. Chaque changement est écrit immédiatement (sauf -DryRun).": "Advanced engine settings. The value shown is the one in use today; 0 keeps the engine default. Every change is saved immediately.",
    "Enregistré :": "Saved:",
    "pas encore appliqué (une session tourne) :": "not applied yet (the game is running):",
    "refusé :": "refused:",
    "le pont n'a lancé aucun processus": "the launcher did not start any process",
    "le pont n'a pas répondu": "the launcher did not answer",
    "Enregistré :": "Saved:",
    "pas encore appliqué (une session tourne) :": "not applied yet (the game is running):",
    "refusé :": "refused:",
    /* [B5-B6-B10 15/12] assistant de premier lancement, disques, rapport de bug */
    "{n} Go": "{n} GB",
    "{n} Mo": "{n} MB",
    "la version PC n’est pas encore fabriquée": "the PC version has not been built yet",
    "la version PC ne correspond pas à la version testée : fabriquez-la de nouveau": "the PC version does not match the tested version: build it again",
    "les fichiers de votre copie du jeu sont introuvables (dossier déplacé ou disque débranché)": "the files of your game copy cannot be found (folder moved or drive unplugged)",
    "Préparer le jeu": "Set up the game",
    "La version PC n’a pas été fabriquée : {r}.": "The PC version was not built: {r}.",
    "Corrigez le point indiqué ou choisissez une autre copie, puis réessayez. Votre copie du jeu n’a pas été modifiée.": "Fix the item above or choose another copy, then try again. Your game copy was not modified.",
    "Fabrication impossible": "Build failed",
    "Version PC pas encore fabriquée": "PC version not built yet",
    "Suivez les étapes de l’écran « Jeu installé ».": "Follow the steps on the “Installed game” screen.",
    "Archstone part de votre propre copie du jeu : il la trouve, la vérifie, puis fabrique la version PC dans un dossier séparé. Votre copie n’est jamais modifiée.": "Archstone starts from your own copy of the game: it finds it, checks it, then builds the PC version in a separate folder. Your copy is never modified.",
    "Version PC": "PC version",
    "Fabriquer de nouveau": "Build again",
    "Créer un rapport de bug": "Create a bug report",
    "Crée un fichier zip sur ce PC : journaux du dernier lancement, réglages, matériel et image de la fenêtre du jeu si le jeu tourne. Rien n’est envoyé.": "Creates a zip file on this PC: logs of the last launch, settings, hardware and a picture of the game window if the game is running. Nothing is sent.",
    "vérification de la copie…": "checking the copy…",
    "copie des programmes du jeu…": "copying the game programs…",
    "liaison des données du jeu (elles ne sont pas recopiées)…": "linking the game data (it is not copied)…",
    "conversion du programme pour le PC…": "converting the program for PC…",
    "contrôle du résultat…": "checking the result…",
    "{e} {s} s · une à deux minutes, une seule fois": "{e} {s} s · one to two minutes, once only",
    "Dossier du jeu": "Game folder",
    "Identité du jeu": "Game identity",
    "Version du jeu": "Game version",
    "Programme du jeu": "Game program",
    "Programme du jeu intact": "Game program intact",
    "Module système du jeu": "Game system module",
    "Module réseau du jeu": "Game network module",
    "Outil de conversion": "Conversion tool",
    "Bibliothèques de la version PC": "PC version libraries",
    "Fichiers d’exécution": "Runtime files",
    "Espace disque": "Disk space",
    "Dossier de la version PC": "PC version folder",
    "ce dossier contient un autre jeu ou une autre édition": "this folder holds another game or another edition",
    "la copie n’est pas en version 01.007.000": "the copy is not version 01.007.000",
    "le programme du jeu (eboot.bin) est différent de celui attendu": "the game program (eboot.bin) differs from the expected one",
    "un module du jeu est absent ou différent": "a game module is missing or different",
    "l’outil de conversion est absent : réinstallez Archstone": "the conversion tool is missing: reinstall Archstone",
    "les bibliothèques de la version PC sont incomplètes : réinstallez Archstone": "the PC version libraries are incomplete: reinstall Archstone",
    "des fichiers d’exécution manquent : réinstallez Archstone": "runtime files are missing: reinstall Archstone",
    "espace disque insuffisant": "not enough disk space",
    "le dossier de la version PC est mal placé par rapport à votre copie du jeu": "the PC version folder is badly placed relative to your game copy",
    "l’ancienne version PC est utilisée par un autre programme": "the previous PC version is in use by another program",
    "impossible d’écrire dans le dossier d’Archstone": "cannot write to the Archstone folder",
    "impossible de lire ou de copier un fichier du jeu": "cannot read or copy a game file",
    "impossible de relier les données du jeu (le disque doit être au format NTFS)": "cannot link the game data (the drive must be NTFS)",
    "l’outil de conversion n’a pas pu démarrer": "the conversion tool could not start",
    "la conversion du programme a échoué": "the program conversion failed",
    "les sauvegardes n’ont pas pu être recopiées": "the saves could not be copied over",
    "la fabrication s’est arrêtée avant la fin": "the build stopped before the end",
    "le jeu est en cours : fermez-le d’abord": "the game is running: close it first",
    "analyse des disques en cours… (jusqu’à 30 s)": "scanning the drives… (up to 30 s)",
    "analyse impossible": "scan failed",
    "Disques {d} · {n} dossiers examinés en {s} s · copies compatibles : {c}": "Drives {d} · {n} folders scanned in {s} s · compatible copies: {c}",
    "votre copie est ailleurs ? Choisissez son dossier": "is your copy elsewhere? Choose its folder",
    "Le jeu est prêt": "The game is ready",
    "La version PC est fabriquée ({s}, {t} s). Votre copie du jeu n’a pas changé.": "The PC version is built ({s}, {t} s). Your game copy is unchanged.",
    "L’ancienne version est gardée ici : {p}": "The previous version is kept here: {p}",
    "Vous pouvez jouer, ou régler l’image dans « Paramètres ».": "You can play, or adjust the picture in “Settings”.",
    "Aller à l’accueil": "Go to Play",
    "l’ancienne version a été remise en place": "the previous version was put back",
    "Fabrication en cours…": "Building…",
    "Tout est prêt : le jeu se lance depuis l’accueil.": "Everything is ready: start the game from the Play screen.",
    "Analyse en cours…": "Scanning…",
    "Cherchez votre copie du jeu sur vos disques, ou choisissez son dossier ci-dessous.": "Look for your game copy on your drives, or choose its folder below.",
    "Cette copie ne convient pas : {r}. Choisissez-en une autre.": "This copy cannot be used: {r}. Choose another one.",
    "Vérification en cours…": "Checking…",
    "Lecture de votre copie du jeu…": "Reading your game copy…",
    "Vérifier la copie": "Check the copy",
    "Copie trouvée. Vérifiez qu’elle est complète et que la version PC peut être fabriquée ici.": "Copy found. Check that it is complete and that the PC version can be built here.",
    "Fabriquer la version PC": "Build the PC version",
    "La copie est bonne. Fabriquez la version PC : une à deux minutes, une seule fois.": "The copy is good. Build the PC version: one to two minutes, once only.",
    "Fabrication": "Build",
    "Prêt": "Ready",
    "Étape {n} sur 4": "Step {n} of 4",
    "{f} libres sur {t}": "{f} free of {t}",
    "Aucune copie du jeu pour l’instant.": "No game copy yet.",
    "Aucune copie choisie": "No copy chosen",
    "Analysez les disques ou choisissez un dossier.": "Scan the drives or choose a folder.",
    "attendu : {a} · trouvé : {b}": "expected: {a} · found: {b}",
    "Ressources du jeu": "Game resources",
    "Copie incomplète": "Incomplete copy",
    "Fabriquée et conforme à la version testée": "Built, matches the tested version",
    "Emplacement": "Location",
    "Pas encore fabriquée": "Not built yet",
    "Elle sera écrite ici : {p}": "It will be written here: {p}",
    "Données du jeu": "Game data",
    "reliées à votre copie, sans la recopier : gardez-la à sa place": "linked to your copy without duplicating it: keep it in place",
    "Fabriquer de nouveau la version PC ?": "Build the PC version again?",
    "L’ancienne version est archivée à côté, jamais supprimée. Sauvegardes et réglages sont repris.": "The previous version is archived next to it, never deleted. Saves and settings are carried over.",
    "Image de la fenêtre du jeu : incluse.": "Picture of the game window: included.",
    "Image du jeu : aucune, le jeu n’est pas lancé.": "Game picture: none, the game is not running.",
    "Image du jeu : aucune, sa fenêtre est réduite.": "Game picture: none, its window is minimised.",
    "Image du jeu : la capture n’a rien donné.": "Game picture: the capture gave nothing.",
    "Rapport de bug créé": "Bug report created",
    "Clavier et souris": "Keyboard and mouse",
    "Changer les touches": "Change the keys",
    "Chaque action du jeu, avec deux touches au choix. Les icônes du jeu suivent. En jeu, F7 coupe ou rallume la caméra à la souris.": "Every action of the game, with two keys of your choice. The icons in the game follow. In game, F7 turns the mouse camera off or on.",
    "Avancer": "Move forward",
    "Reculer": "Move back",
    "Aller à gauche": "Move left",
    "Aller à droite": "Move right",
    "Agir, valider": "Interact, confirm",
    "Rouler, courir, retour": "Roll, run, back",
    "Attaque": "Attack",
    "Attaque forte": "Strong attack",
    "Garde": "Guard",
    "Parade, main gauche": "Parry, left hand",
    "Utiliser l’objet": "Use item",
    "Arme à deux mains": "Two-hand weapon",
    "Verrouiller la cible": "Lock on",
    "Bouton L3": "L3 button",
    "Sort suivant": "Next spell",
    "Objet suivant": "Next item",
    "Arme de gauche": "Left weapon",
    "Arme de droite": "Right weapon",
    "Menu": "Menu",
    "Pavé tactile, gauche": "Touchpad, left",
    "Pavé tactile, droite": "Touchpad, right",
    "Caméra à la souris": "Mouse camera",
    "Clic gauche": "Left click",
    "Clic droit": "Right click",
    "Clic molette": "Middle click",
    "Souris 4": "Mouse 4",
    "Souris 5": "Mouse 5",
    "Molette haut": "Wheel up",
    "Molette bas": "Wheel down",
    "Touches d’origine": "Default keys",
    "Enregistrer": "Save",
    "Clique sur une case, puis appuie sur la touche, le bouton de souris ou tourne la molette. Échap annule.": "Click a box, then press the key or mouse button, or turn the wheel. Esc cancels.",
    "Cette touche sert déjà à : {x}. Change celle-là d’abord.": "This key is already used for: {x}. Change that one first.",
    "Échangée avec : {x}": "Swapped with: {x}",
    "Retirée de : {x}": "Removed from: {x}",
    "Les touches F1 à F12 servent à Archstone.": "F1 to F12 are used by Archstone.",
    "Cette touche ne peut pas être utilisée.": "This key cannot be used.",
    "Pas enregistré : {r}": "Not saved: {r}",
    "Signaler sur GitHub": "Report on GitHub",
    "Il contient les journaux, les réglages, le matériel et les pannes graves notées par Windows, sans ton nom ni tes dossiers.": "It holds the logs, the settings, the hardware and the serious faults noted by Windows, without your name or your folders.",
    "{n} fichier(s) réunis.": "{n} file(s) collected.",
    "Rien n’est envoyé : le fichier reste sur ce PC.": "Nothing is sent: the file stays on this PC.",
    "absent": "missing",
    "illisible": "unreadable",
    'Archstone — Accueil': 'Archstone — Home',
    'Réglage expérimental · appliqué au prochain lancement': 'Experimental setting · applied at the next launch',
    'Archstone — Jeu installé': 'Archstone — Installed game',
    'Archstone — Paramètres': 'Archstone — Settings',
    'Archstone — Avancé / Diagnostic': 'Archstone — Advanced / Diagnostics',
    'Archstone — En jeu': 'Archstone — In game',
    'Archstone — Modes d\'overlay': 'Archstone — Overlay modes',
    'Jouer': 'Play',
    'Jeu installé': 'Installed game',
    'Paramètres': 'Settings',
    'Avancé / Diagnostic': 'Advanced / Diagnostics',
    'Archstone [VERSION]': 'Archstone [VERSION]',
    'build [SHA] · [DATE]': 'build [SHA] · [DATE]',
    'Navigation du launcher': 'Launcher navigation',
    'PORTAGE PC NATIF': 'NATIVE PC PORT',
    'Détecté et vérifié': 'Detected and verified',
    'PPSA01341 · version [VERSION]': 'PPSA01341 · version [VERSION]',
    'À jour': 'Up to date',
    'Construit le [DATE]': 'Built on [DATE]',
    'pipelines prêtes': 'pipelines ready',
    'Cache de [TAILLE] Go': 'Cache [TAILLE] GB',
    'JOUER': 'PLAY',
    'Nécessite votre propre dump du jeu. Aucun fichier du jeu n\'est fourni.': 'Requires your own game dump. No game file is provided.',
    'Le launcher cherche votre dump sur vos disques, le vérifie, puis construit une seule fois la version PC.': 'The launcher finds your dump on your drives, verifies it, then builds the PC version once.',
    'Copies du jeu trouvées': 'Game copies found',
    'Analyse de C:, D: et E: terminée': 'Scan of C:, D: and E: finished',
    'Analyser à nouveau': 'Scan again',
    'Choisir un dossier…': 'Choose a folder…',
    'Vérification': 'Check',
    'Build (une seule fois)': 'Build (once only)',
    'Étape 3 sur 5 · environ [N] min restantes · vous pouvez utiliser votre PC': 'Step 3 of 5 · about [N] min left · you can keep using your PC',
    'Réparer': 'Repair',
    'Voir le journal': 'View the log',
    'CONSTRUIRE': 'BUILD',
    'Première exécution : quelques minutes. Les lancements suivants réutilisent le cache.': 'First run: a few minutes. Later launches reuse the cache.',
    '[IMAGE DU JEU EN ARRIÈRE-PLAN]': '[GAME IMAGE IN BACKGROUND]',
    'MODE COMPACT': 'COMPACT MODE',
    'Générés [N] fps · 2x': 'Generated [N] fps · 2x',
    'MODE DÉTAILLÉ': 'DETAILED MODE',
    'Générés (2x)': 'Generated (2x)',
    'Réels': 'Actual',
    'Temps par image': 'Frame time',
    '1 % bas': '1% low',
    'Courbe des temps par image': 'Frame time graph',
    'Résolution [W] × [H] · FSR 3.1': 'Resolution [W] × [H] · FSR 3.1',
    'Aperçu du menu en jeu — les réglages ci-dessous sont dessinés par le jeu ; rien ici n\'agit sur le port.': 'In-game menu preview — the settings below are drawn by the game; nothing here affects the port.',
    'Préréglage': 'Preset',
    'Auto (selon la VRAM)': 'Auto (by VRAM)',
    'Bas': 'Low',
    'Moyen': 'Medium',
    'Élevé': 'High',
    'Ultra': 'Ultra',
    'Échelle de rendu': 'Render scale',
    'Mise à l\'échelle': 'Upscaling',
    'Aucune': 'None',
    'DLSS (cartes NVIDIA)': 'DLSS (NVIDIA cards)',
    'Bilinéaire': 'Bilinear',
    'Illimitée': 'Unlimited',
    'Génération d\'images': 'Frame generation',
    'Désactivée': 'Off',
    'Vitesse du jeu': 'Game speed',
    'Par image': 'Per frame',
    'Temps réel': 'Real time',
    'Overlay de performances': 'Performance overlay',
    'Désactivé': 'Off',
    'Compact (FPS réels + générés)': 'Compact (actual + generated FPS)',
    'Détaillé (temps, CPU/GPU, courbe)': 'Detailed (timings, CPU/GPU, graph)',
    'Position': 'Position',
    'En haut à droite': 'Top right',
    'En haut à gauche': 'Top left',
    'En bas à droite': 'Bottom right',
    'En bas à gauche': 'Bottom left',
    'Retour au launcher': 'Back to the launcher',
    'Aucune modification': 'No change',
    'Chaque réglage est écrit dès qu\'il change : la ligne d\'état, à droite, dit exactement quel fichier a été modifié ou si la valeur n\'est que mémorisée (aucun levier correspondant dans le port).': 'Each setting is written as soon as it changes: the status line on the right states exactly which file was modified, or that the value is only remembered (no matching lever in the port).',
    'Graphismes': 'Graphics',
    'Performances': 'Performance',
    'Affichage': 'Display',
    'Préréglage qualité': 'Quality preset',
    'Résolution interne': 'Internal resolution',
    'Filtre de présentation': 'Presentation filter',
    'Limite d\'images par seconde': 'Frames per second limit',
    'Bas': 'Low',
    'Moyen': 'Medium',
    'Élevé': 'High',
    'Personnalisé': 'Custom',
    '2160p · 3840 × 2160 (natif)': '2160p · 3840 × 2160 (native)',
    'Aucun (image brute)': 'None (raw image)',
    'FSR 1 (EASU + RCAS)': 'FSR 1 (EASU + RCAS)',
    'CMAA2 (anticrénelage)': 'CMAA2 (anti-aliasing)',
    'RCAS (netteté 1:1)': 'RCAS (1:1 sharpening)',
    'Activé (fifo)': 'On (fifo)',
    'Sans attente, sans déchirure (mailbox)': 'No wait, no tearing (mailbox)',
    'Désactivé (immediate)': 'Off (immediate)',
    /* [coherence 14/12] libelles alignes sur le menu en jeu */
    '4K natif (3840 × 2160)': '4K native (3840 × 2160)',
    '1440p (2560 × 1440)': '1440p (2560 × 1440)',
    '1080p (1920 × 1080)': '1080p (1920 × 1080)',
    'V-Sync (Fifo)': 'V-Sync (Fifo)',
    'Sans déchirure (Mailbox)': 'No tearing (Mailbox)',
    'Désactivé (Immediate)': 'Off (Immediate)',
    "Taille à laquelle le jeu calcule l'image, avant l'affichage dans la fenêtre. 4K natif est la plus nette ; 1440p et 1080p allègent la carte graphique. Prend effet au prochain lancement.": 'Size at which the game renders the image, before it is shown in the window. 4K native is the sharpest; 1440p and 1080p lighten the graphics card. Takes effect on next launch.',
    "Sans déchirure (conseillé) : image complète, faible latence. V-Sync : calé sur la fréquence de l'écran. Désactivé : latence minimale, déchirures possibles. Prend effet au prochain lancement.": 'No tearing (recommended): complete image, low latency. V-Sync: locked to the display refresh rate. Off: lowest latency, tearing possible. Takes effect on next launch.',
    'Activé, dernière image prête': 'On, latest image ready',
    'Plein écran exclusif — non disponible': 'Exclusive fullscreen — not available',
    'Non disponible, et pourquoi': 'Not available, and why',
    'Contrôles & langue': 'Controls & language',
    'Avancé': 'Advanced',
    'Résolution': 'Resolution',
    '720p · 1280 × 720': '720p · 1280 × 720',
    '900p · 1600 × 900': '900p · 1600 × 900',
    '1080p · 1920 × 1080': '1080p · 1920 × 1080',
    '1440p · 2560 × 1440': '1440p · 2560 × 1440',
    '2160p (4K) · 3840 × 2160': '2160p (4K) · 3840 × 2160',
    'Native ·': 'Native ·',
    'écran': 'screen',
    'Étirer l\'image sur toute la fenêtre': 'Stretch the image over the whole window',
    'Échelle de rendu interne — mémorisé seulement': 'Internal render scale — remembered only',
    '100 % — aucun levier d\'échelle de rendu dans le port : la valeur est mémorisée dans state\\settings.json': '100 % — the port has no render-scale lever: the value is remembered in state\\settings.json',
    'Limite d\'images par seconde': 'Frame rate limit',
    'Fréquence d\'écran annoncée au jeu': 'Refresh rate reported to the game',
    'V-Sync': 'V-Sync',
    'Activé — Fifo (attend le rafraîchissement)': 'On — Fifo (waits for the refresh)',
    'Mailbox (triple tampon)': 'Mailbox (triple buffered)',
    'Désactivé — Immédiat (aucune attente)': 'Off — Immediate (no wait)',
    'Mode d\'affichage': 'Display mode',
    'Fenêtré': 'Windowed',
    'Plein écran': 'Fullscreen',
    'Sans bordure — non pris en charge par le port': 'Borderless — not supported by the port',
    'Écran — mémorisé seulement': 'Monitor — remembered only',
    'Écran principal (détecté par l\'hôte)': 'Primary monitor (detected by the host)',
    'Aucun levier d\'écran dans le port : la valeur est mémorisée dans state\\settings.json': 'The port has no monitor lever: the value is remembered in state\\settings.json',
    'Langue de l\'interface': 'Interface language',
    'Français': 'French',
    'English': 'English',
    'Appliquée immédiatement à tout le launcher, sans redémarrage (state\\settings.json).': 'Applied immediately to the whole launcher, without restarting (state\\settings.json).',
    'Langue du jeu (interface et sous-titres)': 'Game language (interface and subtitles)',
    'Icônes de manette — mémorisé seulement': 'Controller icons — remembered only',
    'Aucun levier d\'icônes : les icônes sont dessinées par le jeu, la valeur est mémorisée dans state\\settings.json': 'No icon lever: icons are drawn by the game, the value is remembered in state\\settings.json',
    'Manette': 'Controller',
    'Tester la manette…': 'Test the controller…',
    'Ouvre le panneau de test Windows (joy.cpl) : boutons, axes et retour haptique y sont testés réellement.': 'Opens the Windows test panel (joy.cpl): buttons, axes and haptics are actually tested there.',
    'Cache de shaders : lecture…': 'Shader cache: reading…',
    'Purger le cache de shaders': 'Purge the shader cache',
    'Fichiers du jeu (PRX déployés)': 'Game files (deployed PRX)',
    'Vérifier les fichiers': 'Verify files',
    'Sauvegardes': 'Saves',
    'Ouvrir le dossier': 'Open the folder',
    'Sauvegarder maintenant': 'Back up now',
    'Activée': 'On',
    'en garder': 'keep',
    'Archives enregistrées à côté du jeu ; rotation : seules les N plus récentes sont conservées. Aucune écriture en mode vérification.': 'Archives are saved next to the game; rotation keeps only the N most recent. No write in check mode.',
    'Valeurs par défaut': 'Defaults',
    'ENREGISTRER': 'SAVE',
    'Leviers écrits au prochain lancement': 'Levers written for the next launch',
    'Diagnostic': 'Diagnostics',
    'Trace GPU': 'GPU trace',
    'Scout de l\'ordonnanceur': 'Scheduler scout',
    'Ouvrir le dossier des logs': 'Open the log folder',
    'Journal du dernier lancement': 'Log of the last launch',
    'Options expérimentales': 'Experimental options',
    'Le thread invité cède son quantum au lieu de tourner': 'The guest thread yields instead of spinning',
    'Attente bloquante maximale, en millisecondes': 'Maximum blocking wait, in milliseconds',
    'Nombre de tours de spin avant l\'attente bloquante': 'Spin rounds before the blocking wait',
    'Parque le thread pendant le balayage des descripteurs': 'Parks the thread while scanning descriptors',
    'Soumission rapide des command buffers (0, 1 ou 2)': 'Fast command buffer submission (0, 1 or 2)',
    'Soumission rapide côté APS5 (0 ou 1)': 'APS5-side fast submission (0 or 1)',
    'Chemin rapide pour les DCB': 'Fast path for DCBs',
    'Microsecondes de spin GPU avant attente': 'Microseconds of GPU spin before waiting',
    'Microsecondes de spin à la remise du travail': 'Microseconds of spin at work handoff',
    'Budget de spin par image': 'Spin budget per frame',
    'Mode de sémaphore de spin': 'Spin semaphore mode',
    'Garde contre les stores sur pointeur nul': 'Guard against null-pointer stores',
    'Jeu de correctifs à l\'exécution (0 = aucun)': 'Runtime patch set (0 = none)',
    'Enregistré': 'Saved',
    'Échec': 'Failed',
    'Fermer': 'Close', 'Réduire': 'Minimize', 'Agrandir': 'Maximize',
    'Annuler': 'Cancel',
    'Continuer': 'Continue',
    'Ce réglage est mémorisé seulement': 'This setting is remembered only',
    'Écrit au prochain lancement :': 'Written for the next launch:',
    'Mémorisé seulement :': 'Remembered only:',
    'Refusé par le port :': 'Refused by the port:',
    'Aucun levier modifié.': 'No lever changed.',
    'Purger le cache de shaders ? Le fichier est renommé en .bak horodaté, jamais supprimé.': 'Purge the shader cache? The file is renamed to a timestamped .bak, never deleted.',
    'Le jeu tourne : les leviers ne sont pas modifiés.': 'The game is running: levers are not modified.',
    'Sauvegarde créée :': 'Backup created:',
    'Aucune sauvegarde à archiver.': 'Nothing to back up.',
    'Vérification terminée.': 'Verification finished.',
    'Ce bouton a besoin du jeu fermé.': 'This button needs the game to be closed.',
    'ressources': 'resources',
    'préparés par le jeu': 'prepared by the game',
    'aucun fichier': 'no file',
    '{n} fichiers modifiés': '{n} files changed',
    'fichiers conformes': 'files match',
    '{n} images/s au dernier lancement': '{n} frames/s on the last launch',
    'aucune mesure en jeu : le jeu n\'a pas encore été lancé': 'no in-game measurement yet: the game has not run',
    'Chaque réglage s\'applique au prochain lancement ; la ligne d\'état, à droite, confirme l\'enregistrement. Aucun réglage sans effet réel sur le jeu n\'est proposé ici.': 'Each setting applies at the next launch; the status line on the right confirms it was saved. No setting without a real effect on the game is offered here.',
    'Le jeu choisit lui-même sa résolution de rendu et son agrandissement : la valeur qu\'Archstone lui transmet (1280 × 720) ne change ni l\'un ni l\'autre.': 'The game picks its own render resolution and upscaling: the value Archstone passes to it (1280 × 720) changes neither.',
    'Demande une sortie HDR au jeu. Sur un écran ou un mode Windows qui n\'est pas HDR, l\'image reste en SDR.': 'Asks the game for HDR output. On a screen or Windows mode that is not HDR, the image stays in SDR.',
    'Désactivé (recommandé), le jeu garde ses proportions et laisse des bandes noires si la fenêtre n\'a pas le même format. Activé, l\'image remplit la fenêtre et se déforme.': 'Off (recommended): the game keeps its aspect ratio and leaves black bars if the window has another shape. On: the image fills the window and is distorted.',
    'Plafond appliqué par le jeu. « Illimitée » le laisse tourner au maximum de ce que la machine suit.': 'Cap applied by the game. "Unlimited" lets it run as fast as the machine allows.',
    'Le jeu cale sa cadence sur cette valeur : 60 Hz plafonne à 60 images/s ; au-delà de 60, seuls les jeux qui suivent le rafraîchissement montent.': 'The game paces itself on this value: 60 Hz caps at 60 frames/s; above 60, only games that follow the refresh rate go higher.',
    'Activé, l\'image attend le rafraîchissement de l\'écran : pas de déchirure. Désactivé, l\'image arrive plus vite mais peut se déchirer.': 'On: the image waits for the screen refresh, no tearing. Off: the image arrives sooner but may tear.',
    'Appliquée immédiatement à Archstone, sans redémarrage.': 'Applied to Archstone immediately, no restart.',
    'Pas encore réglable depuis Archstone : le jeu démarre dans sa langue d\'origine. Ce réglage apparaîtra quand il changera vraiment quelque chose.': 'Not adjustable from Archstone yet: the game starts in its original language. This setting appears once it really changes something.',
    'La manette se teste dans Windows ; Archstone ne capture ni ne remplace les entrées du jeu.': 'The controller is tested in Windows; Archstone neither captures nor replaces the game inputs.',
    'Fichiers du jeu': 'Game files',
    'Lecture seule : comparaison des fichiers du jeu installés avec la référence d\'Archstone (nom et taille). Aucun fichier n\'est modifié.': 'Read only: the installed game files are compared with the Archstone reference (name and size). No file is modified.',
    'Sauvegarde automatique avant chaque lancement (archive horodatée de la sauvegarde du jeu)': 'Automatic backup before each launch (timestamped archive of the game save)',
    'Journal, mesures et détails techniques du dernier lancement': 'Log, measurements and technical details of the last launch',
    'Ouvrir le diagnostic': 'Open diagnostics',
    'Enregistré : ': 'Saved: ',
    /* [archstone-save] retour du bouton ENREGISTRER */
    'Enregistré ✓': 'Saved ✓',
    'Enregistré ✓ — réglages déjà à jour': 'Saved ✓ — settings already up to date',
    'Enregistrement…': 'Saving…',
    'aucune réponse du lanceur ({s} s)': 'no reply from the launcher ({s} s)',
    /* [archstone-options] DLSS / FSR listes mais non disponibles */
    'Mise à l\'échelle temporelle (DLSS, FSR)': 'Temporal upscaling (DLSS, FSR)',
    'Aucune — ce port n\'utilise aucun upscaler temporel': 'None — this port uses no temporal upscaler',
    'DLSS (cartes NVIDIA) — non disponible dans ce port': 'DLSS (NVIDIA cards) — not available in this port',
    'FSR 2 / 3 — non disponible dans ce port': 'FSR 2 / 3 — not available in this port',
    'Les deux options restent affichées pour être vues, jamais proposées : le port ne contient ni DLSS ni FSR 2/3 (aucun levier de mise à l\'échelle temporelle). Le filtre de présentation ci-dessus, lui, existe : FSR 1 y redresse une image rendue en plus petit, sans changer la résolution interne.': 'Both options stay listed so they can be seen, never offered: this port contains neither DLSS nor FSR 2/3 (no temporal upscaling lever). The presentation filter above does exist: FSR 1 upscales an image rendered smaller, without changing the internal resolution.',
    'pas encore appliqué (une session tourne) : ': 'not applied yet (a session is running): ',
    'mode vérification : rien n\'a été écrit': 'check mode: nothing was written',
    'Écran technique : mesures et leviers du moteur': 'Technical screen: engine measurements and levers',
    'ACCUEIL': 'HOME',
    'EN JEU': 'IN GAME',
    'PARAMÈTRES': 'SETTINGS',
    'SHADERS': 'SHADERS',
    'Le jeu démarre. La préparation s\'affiche dans la fenêtre du jeu.': 'The game is starting. The preparation is shown in the game window.',
    'Le jeu s\'est fermé.': 'The game has closed.',
    'aucun processus du jeu n\'a démarré (25 s)': 'no game process started (25 s)',
    'IMAGES PAR SECONDE': 'FRAMES PER SECOND',
    'DURÉE DU LANCEMENT': 'LAUNCH DURATION',
    'DURÉE DU DERNIER LANCEMENT': 'LAST LAUNCH DURATION',
    'FICHIERS DU JEU': 'GAME FILES',
    'AFFICHER LE JEU': 'SHOW THE GAME',
    'Analyser les disques': 'Scan the drives',
    'Manette & interface': 'Controller & interface',
    'Comment Archstone utilise ce dossier': 'How Archstone uses this folder',
    'Vérification de la copie choisie': 'Check of the chosen copy',
    'Archstone cherche votre copie du jeu sur vos disques, vérifie qu\'elle est complète, puis lance le jeu depuis ce dossier. Rien n\'est compilé ni construit ici.': 'Archstone looks for your copy of the game on your drives, checks that it is complete, then launches the game from that folder. Nothing is compiled or built here.',
    'Le jeu tourne dans sa propre fenêtre. Archstone ne dessine rien par-dessus : l\'image et les menus sont ceux du jeu.': 'The game runs in its own window. Archstone draws nothing over it: the image and the menus are the game\'s.',
    'Ces deux chiffres viennent du dernier lancement mesuré, pas d\'une lecture en direct : Archstone ne mesure pas les images pendant que le jeu tourne.': 'Both figures come from the last measured launch, not from a live reading: Archstone does not measure frames while the game runs.',
    'Aucun lancement enregistré pour l\'instant : le journal du dernier lancement s\'affiche ici.': 'No launch recorded yet: the log of the last launch is shown here.',
    'Plafond transmis au jeu. « Illimitée » ne le plafonne pas.': 'Cap passed to the game. "Unlimited" leaves it uncapped.',
    'Fréquence d\'écran transmise au jeu : 60 Hz est la valeur sûre sur un écran 60 Hz.': 'Screen rate passed to the game: 60 Hz is the safe value on a 60 Hz screen.',
    'ressources —': 'resources —',
    'Archives dans ': 'Archives in ',
    'le dossier de sauvegardes': 'the saves folder',
    'Archstone — À propos': 'Archstone — About',
    'À propos et licences': 'About & licences',
    'À propos': 'About',
    'Retour à l\'accueil': 'Back to home',
    'À PROPOS': 'ABOUT',
    'Le lanceur': 'The launcher',
    'Licences': 'Licences',
    'Vos données': 'Your data',
    'Archstone lance et entretient le portage PC natif du jeu. Il ne fournit aucun fichier du jeu : il utilise votre propre copie et ne la modifie pas.': 'Archstone launches and maintains the native PC port of the game. It provides no game file: it uses your own copy and does not modify it.',
    'Projet indépendant, sans lien avec les titulaires des marques du jeu. Les marques et les contenus appartiennent à leurs titulaires respectifs.': 'Independent project, not affiliated with Sony Interactive Entertainment or FromSoftware. "Demon\'s Souls" and its marks belong to their owners.',
    'Archstone est distribué sous licence GNU General Public License, version 2. Il reprend des parties de deux projets publiés sous cette même licence, et les cite ici comme la licence l\'exige :': 'Archstone is released under the GNU General Public License, version 2. It reuses parts of two projects published under the same licence and credits them here, as the licence requires:',
    '— exécution de binaires PS5 sur PC, licence GNU GPL v2.': '— running PS5 binaries on PC, GNU GPL v2 licence.',
    '— travaux d\'émulation PS4/PS5, licence GNU GPL v2.': '— PS4/PS5 emulation work, GNU GPL v2 licence.',
    'Le texte intégral de la licence accompagne l\'archive du projet ; il est aussi publié par la Free Software Foundation. Les sources de ces deux projets restent disponibles auprès de leurs auteurs, sous la même licence.': 'The full licence text ships with the project archive and is also published by the Free Software Foundation. The sources of both projects remain available from their authors under the same licence.',
    'Aucune garantie n\'est fournie, dans la mesure permise par la loi.': 'No warranty is provided, to the extent permitted by law.',
    'Archstone n\'envoie rien sur Internet. Tout reste sur votre PC : réglages, journaux, sauvegardes et archives.': 'Archstone sends nothing over the internet. Everything stays on your PC: settings, logs, saves and archives.',
    'Aucun dossier de jeu connu. « Analyser les disques » cherche un dossier de jeu sur les disques fixes ; « Choisir un dossier… » ouvre le sélecteur Windows.': 'No known game folder. "Scan the drives" looks for a game folder on fixed drives; "Choose a folder…" opens the Windows picker.',

    'Archstone cherche votre copie du jeu sur vos disques, vérifie son identité, puis construit une seule fois l\'exécutable PC dans un dossier séparé. Votre copie n\'est jamais modifiée.': 'Archstone finds your game copy on your drives, verifies its identity, then builds the PC executable once, in a separate folder. Your copy is never modified.',
    'Construire le jeu localement': 'Build the game locally',
    'Construire': 'Build',
    'Copie du jeu': 'Game copy',
    'Version 01.007.000': 'Version 01.007.000',
    'Exécutable PC': 'PC executable',
    'aucune copie choisie : analysez les disques ou choisissez un dossier': 'no copy chosen: scan the drives or choose a folder',
    '{p} · eboot de {s} Mo · {n} module(s) .prx': '{p} · eboot of {s} MB · {n} .prx module(s)',
    'lue dans sce_sys\\param.json': 'read from sce_sys\\param.json',
    'version {v} détectée : 01.007.000 attendue': 'version {v} detected: 01.007.000 required',
    'impossible : le relinkeur est absent': 'not possible: the relinker is missing',
    'non faite': 'not built',
    'construite le {d} · exécutable de {s} Mo · {n} module(s) converti(s)': 'built on {d} · executable of {s} MB · {n} module(s) converted',
    'construite pour une autre copie du jeu': 'built for another game copy',
    'aucune copie du jeu sur ces disques': 'no game copy on these drives',
    'construction en cours… (environ 20 s, une seule fois)': 'building… (about 20 s, once only)',
    'Jeu construit': 'Game built',
    'construction impossible': 'build failed',
    '{p} · exécutable de {s} Mo · {n} module(s) converti(s) en {t} s · votre copie du jeu n\'a pas changé': '{p} · executable of {s} MB · {n} module(s) converted in {t} s · your game copy is unchanged',
    'copie du jeu introuvable': 'game copy not found',
    'construction non faite': 'not built yet',
    'copie du jeu inutilisable : {r}': 'game copy unusable: {r}',
    'aucune copie du jeu choisie': 'no game copy chosen',
    'Votre copie du jeu est lue, jamais modifiée : Archstone n\'écrit que dans son dossier de construction, builds-joueur. Aucun module n\'est compilé : votre eboot est converti une fois, et le résultat est réutilisé.': 'Your game copy is read, never modified: Archstone only writes to its own build folder, builds-joueur. No module is compiled: your eboot is converted once, and the result is reused.',
    'Construction impossible': 'Build failed',
    'échec inconnu': 'unknown error',
    "Copie du jeu introuvable": "Game copy not found",
    "Archstone ne trouve aucune copie du jeu utilisable.": "Archstone cannot find a usable game copy.",
    "Ouvrez « Jeu installé », puis « Analyser les disques » ou « Choisir un dossier… ».": "Open “Installed game”, then “Scan drives” or “Choose a folder…”.",
    "Version du jeu non reconnue": "Unrecognised game version",
    "La copie détectée est en version {v} ; il faut 01.007.000.": "The detected copy is version {v}; 01.007.000 is required.",
    "Choisissez une copie en version 01.007.000 dans « Jeu installé ».": "Choose a copy in version 01.007.000 in “Installed game”.",
    "Copie du jeu inutilisable": "Game copy unusable",
    "{r}.": "{r}.",
    "Choisissez une autre copie, ou copiez de nouveau le disque du jeu.": "Choose another copy, or copy the game disc again.",
    "Dossier refusé": "Folder refused",
    "Ce dossier ne peut pas servir de copie du jeu : {r}.": "This folder cannot be used as a game copy: {r}.",
    "Choisissez un dossier qui contient sce_sys et sce_module.": "Choose a folder that contains sce_sys and sce_module.",
    "Jeu pas encore construit": "Game not built yet",
    "analyse en cours…": "scan running…",
    "Aucun dossier de jeu connu. « Analyser les disques » cherche un dossier de jeu sur les disques fixes ; « Choisir un dossier… » ouvre le sélecteur Windows.": "No known game folder. “Scan drives” looks for a game folder on fixed drives; “Choose a folder…” opens the Windows picker.",
    "le dossier de sauvegardes du dépôt": "the repository save folder",
    "Écran où naît la fenêtre du jeu": "Screen where the game window appears",
    "Fenêtre du jeu absente": "Game window missing",
    "Le jeu a démarré, mais sa fenêtre n’est pas visible à l’écran.": "The game started, but its window is not visible on screen.",
    "Fermez le jeu, puis relancez-le depuis Archstone. Si la fenêtre reste invisible, redémarrez la session Windows et réessayez.": "Close the game, then start it again from Archstone. If the window stays invisible, sign out of Windows and try again.",
    "Étape {n} sur 3": "Step {n} of 3",
    "Étape suivante": "Next step",
    "Terminé": "Done",
    "Étape 1 : cherchez la copie du jeu sur les disques, ou choisissez son dossier.": "Step 1: look for the game copy on your drives, or choose its folder.",
    "Étape 2 : cette copie n’est pas en version 01.007.000. Relancez l’analyse ou choisissez une autre copie dans la liste.": "Step 2: this copy is not version 01.007.000. Scan again or choose another copy in the list.",
    "Étape 3 : la copie est prête. Construisez l’exécutable PC une seule fois.": "Step 3: the copy is ready. Build the PC executable once.",
    "Les trois étapes sont faites : la copie est reconnue, la version est la bonne, le jeu est construit.": "All three steps are done: the copy is recognised, the version is right, the game is built.",
    "Aucun exécutable PC n’existe encore pour cette copie.": "No PC executable exists yet for this copy.",
    "Lancez l’étape 3 « Construire le jeu » de l’écran Jeu installé.": "Run step 3 “Build the game” on the Installed game screen.",
    "Lancement impossible": "Cannot launch",
    "Le jeu n’est pas prêt : {r}.": "The game is not ready: {r}.",
    "Corrigez le point indiqué, puis cliquez de nouveau sur Jouer.": "Fix the item above, then click Play again.",
    "Réglage refusé": "Setting refused",
    "Le moteur a refusé cette valeur : {r}.": "The engine refused this value: {r}.",
    "Choisissez une valeur proposée dans la liste, puis enregistrez.": "Pick a value from the list, then save.",
    "Analyse impossible": "Scan failed",
    "L’analyse des disques n’a pas abouti.": "The drive scan did not finish.",
    "Relancez l’analyse ; si elle échoue encore, choisissez le dossier à la main.": "Scan again; if it still fails, choose the folder by hand.",
    "Action impossible": "Action failed",
    "Ouvrez « Avancé » puis le journal pour le détail, et réessayez.": "Open “Advanced” and the log for details, then try again.",
    "À faire": "To do",
    "Voir le Debug": "View the log",
    "Mode simulation": "Simulation mode",
    "Aucun lancement réel : la commande a seulement été vérifiée.": "Nothing was launched: only the command was checked.",
    "Relancez Archstone sans -DryRun pour jouer.": "Restart Archstone without -DryRun to play.",
    "Réglages enregistrés": "Settings saved",
    "raison non précisée": "reason not given",
    "copie du jeu introuvable": "game copy not found",
    "version {v} détectée : 01.007.000 attendue": "version {v} detected: 01.007.000 expected",
    "copie du jeu inutilisable : {r}": "game copy unusable: {r}",
    "jeu pas encore construit": "game not built yet",
    "Cache purgé": "Shader cache purged",
    "avant : {a}\naprès : {b}\nrenommé en : {c}": "before: {a}\nafter: {b}\nrenamed to: {c}",
    "Sauvegarde créée": "Backup created",
    "{n} fichier(s), {k} archive(s) retirée(s) par rotation": "{n} file(s), {k} archive(s) removed by rotation",
    "Vérification des fichiers du jeu": "Game file verification",
    "aucun résultat": "no result",
    "analyse impossible": "scan failed",
    "Copie utilisée par le jeu (lien app0) : {p}": "Copy used by the game (app0 link): {p}",
    "Lien app0 absent ou cassé (le jeu ne peut pas démarrer).": "app0 link missing or broken (the game cannot start).",
    "Action : faire repointer le lien app0 vers la copie du jeu par l’installation.": "Action: have the installation point the app0 link at the game copy.",
    "Copie mémorisée, non utilisée par le jeu : {p}": "Remembered copy, not used by the game: {p}",
    "lien du port": "port link",
    "c’est le logement app0 du port, pas une copie du jeu": "this is the port app0 slot, not a game copy",
  };

  /* -------------------------------------------------------------------------
     Moteur multilingue. Le francais est la langue source (les fichiers ui\*.html
     sont ecrits en francais) ; chaque autre langue est un dictionnaire
     {texte français: traduction} charge a la demande depuis ui\lang\<code>.js.
     Les 24 codes ci-dessous sont ceux que le jeu declare lui-meme dans
     sce_sys\param.json (localizedParameters), lus par le launcher.
     ------------------------------------------------------------------------- */

  var LANGS = ['ar-AE', 'da-DK', 'de-DE', 'en-GB', 'en-US', 'es-419', 'es-ES', 'fi-FI', 'fr-CA',
               'fr-FR', 'it-IT', 'ja-JP', 'ko-KR', 'nl-NL', 'no-NO', 'pl-PL', 'pt-BR', 'pt-PT',
               'ru-RU', 'sv-SE', 'th-TH', 'tr-TR', 'zh-Hans', 'zh-Hant'];
  var RTL = { 'ar-AE': true };
  var SCRIPT = { 'ja-JP': 'cjk', 'ko-KR': 'cjk', 'zh-Hans': 'cjk', 'zh-Hant': 'cjk', 'th-TH': 'thai', 'ar-AE': 'arabic' };

  var ATTRS = ['title', 'aria-label', 'placeholder', 'alt'];
  var REG = window.ARCHSTONE_LANGS = window.ARCHSTONE_LANGS || {};
  var LANG = 'fr-FR';
  var PENDING = {};

  /* L'anglais a deux sources : le dictionnaire historique FR -> EN de ce fichier
     (DICT) et les fichiers lang/en-US.js et lang/en-GB.js, qui ne portent que des
     exceptions (autre formulation britannique, libelles propres a l'anglais). Les
     deux doivent se composer : le fichier de langue ecrase DICT entree par entree
     et herite de tout le reste. Sans cette fusion, une entree presente dans DICT
     mais absente du fichier restait en francais. La fusion est refaite des que le
     fichier de langue arrive (il est charge en differe). */
  var EN_MERGED = null;
  var EN_SOURCE = null;

  function dictFor(code) {
    if (!code || code === 'fr-FR') return null;
    if (code === 'en-GB' || code === 'en-US') {
      var override = REG[code] || null;
      if (!EN_MERGED || EN_SOURCE !== override) {
        var merged = {};
        var k;
        for (k in DICT) if (Object.prototype.hasOwnProperty.call(DICT, k)) merged[k] = DICT[k];
        if (override) {
          for (k in override) if (Object.prototype.hasOwnProperty.call(override, k)) merged[k] = override[k];
        }
        EN_MERGED = merged;
        EN_SOURCE = override;
      }
      return EN_MERGED;
    }
    if (REG[code]) return REG[code];
    return null;
  }

  function translateFor(lang, s) {
    if (!s) return s;
    var d = dictFor(lang);
    if (!d) return s;
    var k = s.trim();
    if (!k) return s;
    var hit = d[k];
    if (hit !== undefined && hit !== '') return s.replace(k, hit);
    /* [langue 15/12] Phrase pas encore traduite dans cette langue : l'anglais, qui est la
       langue par defaut. Le francais (fr-CA) garde son texte source. */
    if (lang.indexOf('fr') !== 0 && Object.prototype.hasOwnProperty.call(DICT, k) && DICT[k]) return s.replace(k, DICT[k]);
    return s;
  }

  function translate(s) { return translateFor(LANG, s); }

  /* Chaque noeud garde sa source francaise ET la langue dans laquelle il a ete
     rendu en dernier. Sans cela, changer de langue fait passer l'ancienne
     traduction (allemand) pour une nouvelle source, et la langue suivante ne
     s'applique plus. Un noeud est une nouvelle source seulement si son texte
     n'est ni la source connue, ni ce que la langue precedente aurait produit. */
  function applyNode(node) {
    var t = node.nodeValue;
    if (t === null || t === undefined || !t.trim()) return;
    var rec = node.__abRec;
    if (!rec) {
      rec = node.__abRec = { src: t, lang: LANG };
    } else {
      var prev = translateFor(rec.lang, rec.src);
      if (t !== rec.src && t !== prev) rec.src = t;
    }
    var next = translateFor(LANG, rec.src);
    if (node.nodeValue !== next) node.nodeValue = next;
    rec.lang = LANG;
  }

  function applyAttrs(el) {
    if (!el || !el.getAttribute) return;
    var m = el.__abAttrs;
    if (!m) {
      m = {}; el.__abAttrs = m;
      for (var i = 0; i < ATTRS.length; i++) {
        var a = ATTRS[i];
        if (el.hasAttribute(a)) m[a] = { src: el.getAttribute(a), lang: LANG };
      }
    }
    for (var k in m) {
      if (!Object.prototype.hasOwnProperty.call(m, k)) continue;
      var cur = el.getAttribute(k);
      var rec = m[k];
      if (cur !== null && cur !== rec.src && cur !== translateFor(rec.lang, rec.src)) rec.src = cur;
      var v = translateFor(LANG, rec.src);
      if (cur !== v) el.setAttribute(k, v);
      rec.lang = LANG;
    }
  }

  function walk(root) {
    if (!root) return;
    var walker = document.createTreeWalker(root, NodeFilter.SHOW_TEXT, null);
    var n;
    while ((n = walker.nextNode())) {
      if (n.parentNode && /^(SCRIPT|STYLE)$/.test(n.parentNode.nodeName)) continue;
      applyNode(n);
    }
    var els = root.querySelectorAll ? root.querySelectorAll('*') : [];
    for (var i = 0; i < els.length; i++) applyAttrs(els[i]);
    if (root.nodeType === 1) applyAttrs(root);
  }

  function paintChrome() {
    var html = document.documentElement;
    html.lang = LANG;
    html.dir = RTL[LANG] ? 'rtl' : 'ltr';
    var cls = 'ab-script-' + (SCRIPT[LANG] || 'latin');
    html.className = html.className.replace(/\bab-script-[a-z]+\b/g, '').replace(/\s+/g, ' ').trim();
    html.className = (html.className + ' ' + cls).trim();
  }

  function applyAll() {
    paintChrome();
    var roots = document.querySelectorAll('.archstone-root, #archstone-screens, #archstone-boot, #archstone-skel, #archstone-dialog, #ar-lance, #archstone-winbar');   /* l'ecran « Ouverture du jeu » et la barre de titre restaient en francais (Fate, 22/12 18h01) */
    for (var i = 0; i < roots.length; i++) walk(roots[i]);
    if (document.title) {
      if (!document.__abTitle) document.__abTitle = document.title;
      document.title = translate(document.__abTitle);
    }
  }

  function load(code, done) {
    /* [i18n-fix] Tester REG[code], pas dictFor(code) : pour en-US/en-GB, dictFor()
       fabrique deja un objet a partir du seul DICT, donc la garde renvoyait vrai et le
       fichier lang/en-US.js n'etait JAMAIS charge : les libelles statiques passaient en
       anglais (DICT) et tous les messages dynamiques restaient en francais. */
    var already = !!REG[code];
    if (code === 'fr-FR' || already || PENDING[code]) { if (done) done(); return; }
    PENDING[code] = true;
    var s = document.createElement('script');
    s.src = 'lang/' + code + '.js';
    s.async = true;
    s.onload = function () { delete PENDING[code]; if (done) done(); };
    s.onerror = function () { delete PENDING[code]; if (window.console) console.warn('[i18n] dictionnaire absent : ' + code); if (done) done(); };
    document.head.appendChild(s);
  }

  window.ArchstoneI18n = {
    dict: DICT,
    langs: LANGS,
    get lang() { return LANG; },
    t: translate,
    set: function (code) {
      LANG = (LANGS.indexOf(code) >= 0) ? code : 'fr-FR';
      load(LANG, function () { applyAll(); });
      applyAll();
      return LANG;
    },
    apply: applyAll,
    loaded: function (code) { return !!dictFor(code); }
  };
})();
