<p align="center"><img src="assets/brand/horizontal/passview-horizontal-sur-clair.svg" alt="PassView" width="360"></p>

<p align="center">
<b>Joue sur ta console dans une fenêtre, sans latence ajoutée — et partage le même flux dans OBS.</b><br>
<i>Play your console in a window with zero added latency — and share the same feed in OBS.</i>
</p>

<p align="center">
<a href="https://github.com/Sc4ros/passview-capture/releases/latest">Télécharger / Download</a> ·
<a href="#français">Français</a> ·
<a href="#english">English</a>
</p>

<p align="center"><img src="docs/images/tour.gif" alt="PassView tour" width="800"></p>

> PassView (this project, `passview-capture`) has nothing to do with NirSoft's password-recovery tools of a similar name.

---

## Français

### Ce que fait PassView

Une carte de capture HDMI → USB ne peut être ouverte que par **une seule** application à la fois.
Si tu veux jouer dessus *et* streamer, il faut choisir… sauf avec PassView :

1. PassView ouvre ta carte **une seule fois** ;
2. il l'affiche dans une **fenêtre de jeu** (fenêtrée ou plein écran), sans latence ajoutée ;
3. il envoie la même image à une **caméra virtuelle « PassView Camera »** que tu ajoutes dans OBS, Discord, Teams… ;
4. il joue le **son** de la carte sur ton casque ou tes haut-parleurs.

Fonctionne avec n'importe quelle console (Xbox, PlayStation, Switch…) et n'importe quelle carte UVC
(celles qui marchent sans pilote sous Windows), en 1080p60 et au-delà si la carte le permet.

### Points forts

- **Zéro latence ajoutée** : l'image est affichée dès qu'elle arrive (pas de file d'attente, pas de
  VSync par défaut, flip-model + tearing). Mesuré : **≈ 0,8 ms** entre l'arrivée de l'image et son affichage,
  caméra virtuelle active. L'overlay F3 montre ce chiffre en direct.
- **Caméra virtuelle** sans droits administrateur, renommable, avec une image « Pas de signal » quand
  PassView est fermé. OBS peut être lancé avant ou après PassView.
- **Son** de la carte avec volume et coupure (touche M), file audio limitée à 40 ms pour rester synchro.
- **Ça repart tout seul** : carte débranchée/rebranchée, sortie de veille, changement de résolution,
  console éteinte/rallumée.
- Interface sobre qui **disparaît** quand tu joues (la souris immobile cache tout), avec trois
  **modes** en un clic (Réactif, Fluide, Stream) et le délai de chaque option affiché.
- **L'écran reste allumé** tant que l'image de la console est affichée, même sans toucher au PC.
- **Images générées (option)** : un jeu à 30 images/s s'affiche à 60 images/s ; PassView calcule
  l'image intermédiaire sur la carte graphique avec le réseau de neurones RIFE. Désactivé par défaut
  (voir plus bas).

<p align="center">
<img src="docs/images/control-bar.png" width="49%" alt="Barre de contrôle">
<img src="docs/images/latency-overlay.png" width="49%" alt="Overlay de mesure F3">
</p>

### Installation

1. Télécharge `PassView-vX.Y.Z-win64.zip` dans les [Releases](https://github.com/Sc4ros/passview-capture/releases/latest).
2. Décompresse-le où tu veux (par ex. `Documents\PassView`). Garde **`PassView.exe` et
   `PassViewCamera.dll` dans le même dossier**.
3. Lance `PassView.exe`. Au premier lancement, Windows SmartScreen peut afficher « Windows a protégé
   votre ordinateur » (l'exécutable n'est pas signé) : clique sur **Informations complémentaires →
   Exécuter quand même**.
4. Branche ta carte : PassView la trouve tout seul. Clique sur **C'est parti** : la caméra virtuelle
   est installée pour ton compte Windows (aucune fenêtre d'administration).

Configuration requise : Windows 10 ou 11 64 bits, une carte graphique compatible Direct3D 11
(et Vulkan pour les images générées).

### Raccourcis

| Touche | Action |
|---|---|
| F11, double-clic, Alt+Entrée | Plein écran |
| Échap | Ferme les réglages / quitte le plein écran |
| M | Couper / rétablir le son |
| F3 | Mesures de latence |
| V | VSync (désactivée par défaut = latence minimale) |
| G | Images générées 30 → 60 i/s (désactivées par défaut) |
| Ctrl+, | Réglages |

### Guide OBS

**Image**

1. Lance PassView (avant ou après OBS, peu importe).
2. Dans OBS : **Sources → + → Périphérique de capture vidéo**, nomme-la par ex. « Console ».
3. **Périphérique : `PassView Camera`** (ou le nom que tu lui as donné dans les réglages).
4. Laisse la résolution par défaut (1920 × 1080). L'image est en 16:9 avec des bandes noires si ta
   source a un autre format.

Quand PassView est fermé ou que l'envoi est en pause, OBS affiche une image « PassView — Pas de signal »
au lieu d'un écran noir figé.

> ⚠️ N'ajoute pas ta carte de capture elle-même dans OBS : elle est déjà ouverte par PassView.

<p align="center"><img src="docs/images/settings-camera.png" width="70%" alt="Réglages de la caméra virtuelle"></p>

**Son**

La caméra virtuelle ne transporte que l'image. Pour le son dans OBS :

1. **Sources → + → Capture audio entrant** (*Audio Input Capture*).
2. **Périphérique : l'entrée audio de ta carte** (par exemple « Interface audionumérique (…) » ou
   « Digital Audio Interface (…) »). Plusieurs applications peuvent lire cette entrée en même temps :
   PassView et OBS ne se gênent pas.
3. Si le son paraît légèrement en avance sur l'image dans ton stream, règle un décalage dans OBS :
   **Propriétés audio avancées → Décalage de synchronisation**, essaie 0 à 50 ms.
4. Pour ne pas entendre le son deux fois, laisse la **Surveillance audio** d'OBS sur
   « Monitoring désactivé » (c'est PassView qui le joue dans ton casque).

### Réglages

<p align="center">
<img src="docs/images/settings-image.png" width="49%" alt="Réglages, onglet Image">
<img src="docs/images/settings-fluidite.png" width="49%" alt="Réglages, onglet Fluidité">
</p>

En haut des réglages, trois **modes** règlent tout en un clic :

- **Réactif** : sans images générées, le moins de délai possible (pour les jeux rapides en ligne).
- **Fluide** : images générées (30 → 60 i/s) et écran synchronisé (VSync), ≈ 33 ms de délai en plus.
- **Stream** : comme Fluide, et OBS reçoit aussi les images générées par la caméra virtuelle.

En dessous, cinq onglets : **Image**, **Fluidité**, **Son**, **OBS** et **Avancé**. Chaque option qui
change le délai l'indique dans une petite étiquette (orange : délai en plus, vert : aucun), et les
options qui ne servent pas à ta carte ne sont pas affichées. La barre du bas montre le délai mesuré
(clic : le détail, comme F3).

- **Carte de capture / Résolution** (Image) : « Automatique » choisit la carte la plus adaptée et son
  meilleur mode (1080p60 non compressé de préférence).
- **Netteté** (Image, désactivée par défaut) : rend l'image plus nette à l'écran avec AMD
  FidelityFX CAS, images générées comprises. Les bords et les petits détails ressortent, les zones
  unies restent propres. ≈ 0,1 ms de calcul, aucune latence en plus ; 50 % est un bon départ. La
  caméra virtuelle reçoit l'image d'origine.
- **Nettoyer la compression** (Image, activé par défaut, affiché seulement pour les cartes qui
  envoient du JPEG) : les cartes USB 2.0 ne peuvent pas
  envoyer l'image brute en 1080p60, alors elles la compressent en JPEG, comme une photo : petits
  carrés, contours qui bavent. PassView prend alors ce JPEG lui-même (au lieu de la version que Windows
  en décode), le décompresse sur la carte graphique et en efface les défauts (≈ 1 ms), sans jamais
  s'éloigner de ce que la carte a envoyé. Mesuré avec les tables JPEG d'une vraie
  carte sur 13 images : 0,7 dB plus proche de l'image d'origine en moyenne, jamais moins. Sans effet sur les cartes
  qui envoient l'image sans compression (USB 3).
- **Décompresser sur la carte graphique** (Avancé, activé par défaut, sert seulement avec « Nettoyer la
  compression ») : le JPEG de la carte est
  décompressé par la carte graphique, au lieu du processeur. L'image est la même, à l'octet près, mais
  elle est prête environ 1 ms plus tôt (0,6 ms avec la VSync). Les images abîmées repassent toutes
  seules par le processeur.
- **Plage de couleurs** (Image) : si les noirs paraissent gris ou les couleurs trop fortes, essaie
  Limitée/Complète.
- **Synchroniser avec l'écran (VSync)** (Fluidité, ou touche V) : évite les lignes coupées
  (déchirures) ; chaque image attend le rafraîchissement de l'écran, 8 ms en moyenne.
- **Son** : entrée « Automatique » = l'entrée audio qui appartient physiquement à ta carte ;
  sortie « par défaut » suit Windows quand tu changes de casque.
- **OBS** (caméra virtuelle) : pause, renommage, désinstallation, installation pour tous les comptes
  (administrateur ; seulement si une application ne voit pas la caméra).
- **Images générées (30 → 60 i/s)** dans Fluidité, ou touche G : voir ci-dessous.
- **Nouvelles versions** (Avancé) : au démarrage, PassView demande à GitHub si une version plus
  récente existe (rien d'autre n'est envoyé). Si oui, un point apparaît sur la roue des réglages et
  un bouton ouvre la page de téléchargement. Désactivable.

### Images générées (30 → 60 i/s)

Pour les jeux bloqués à 30 images/s sur un écran 60 Hz. La console envoie toujours 60 images/s en
HDMI, mais chaque image du jeu y est répétée deux fois. Avec l'option activée, PassView repère ces
copies et les remplace par une image calculée à mi-chemin entre deux images du jeu.

L'image du milieu est calculée par le réseau de neurones [RIFE](https://github.com/hzwer/Practical-RIFE)
(v4.22 lite), fait pour l'interpolation d'images. Il estime le mouvement sur une image réduite
(960 × 540), puis PassView construit l'image du milieu en pleine résolution, avec un filtre net
(Catmull-Rom) partout où le mouvement estimé est sûr. Il faut une carte
graphique compatible Vulkan (les cartes AMD, NVIDIA et Intel de ces dernières années le sont) : sans
elle, l'onglet Fluidité l'indique et les images passent telles quelles. Si une image calculée n'est pas prête
à temps, l'image réelle est montrée à la place (jamais d'attente).

- **Coût : ≈ 33 ms de latence en plus** (deux images à 60 Hz), parce qu'il faut avoir reçu l'image
  suivante pour calculer celle du milieu, et que le réseau a besoin de ≈ 10 à 15 ms par image sur une
  carte graphique récente (≈ 13 ms sur une Radeon RX 9060 XT). C'est pour ça que l'option est désactivée par défaut.
- **Elle ne s'enclenche que pour un jeu à 30 images/s** (ou moins : 20-25 images/s sont aussi
  adoucis), en un dixième de seconde environ. Jeu à 40, 45 ou 60 images/s, menus fluides, écran
  fixe : rien n'est calculé ni retardé (le voyant passe en « veille »). En veille, l'option coûte
  environ 0,1 ms. Chaque mise en route ou en veille décale l'image de 33 ms : une fois lancée, elle
  ne s'arrête donc ni pour un moment sans mouvement (moins de 5 secondes) ni quand le jeu va plus
  vite que 30 images/s pendant moins de 2 secondes, et après un passage à 60 images/s (menu fluide), le rythme de
  30 images/s doit tenir une demi-seconde avant qu'elle reparte.
- **Le son suit l'image** : pendant que des images sont calculées, le son de la carte est retardé
  d'autant (33 ms), et revient sans retard en veille. Le passage se fait en jouant le son 2 %
  plus lentement ou plus vite pendant 1 à 2 secondes : pas de coupure ni de saut.
- **Les textes et le HUD restent nets** : les éléments fixes dessinés par-dessus le jeu (score,
  munitions, sous-titres, noms) sont repérés au bout de 2-3 images et ne bougent plus avec le décor
  qui défile derrière.
- **Précision du mouvement** (Fluidité) : *Normale* (960 × 540) ou *Haute* (1088 × 612). En Haute,
  les petits objets et les mouvements fins sont plus justes, sans latence en plus, mais la carte
  graphique travaille ≈ 20 % de plus (≈ 15 ms au lieu de 13 sur une RX 9060 XT). Si elle est
  trop occupée, PassView passe en Normale une minute, puis réessaie la Haute tout seul.
- **Fluidité Prédiction** (onglet Fluidité, expérimental) : **sans délai**. Chaque image du jeu
  s'affiche dès qu'elle arrive, et l'image d'après est devinée : PassView pousse l'image un peu plus
  loin le long du mouvement que l'IA vient de mesurer. Le décor est poussé à part de ce qui est
  devant lui (personnage, arme, voiture) et de l'affichage du jeu, pour que leurs contours restent
  nets ; au bord de l'écran, là où le décor entre, l'image s'étire un peu au lieu de baver. Cartes,
  textes et compteurs sont mémorisés d'une image à l'autre et restent en place, lettres comprises
  (voir le schéma plus bas) : sur une partie enregistrée, la mini-carte reste intacte sur 349 images
  devinées sur 350, et moins de 4 % des lettres d'un HUD transparent bougent. Quand le
  mouvement tourne, s'inverse ou s'arrête presque, la vraie image reste. C'est plus fluide que sans
  images générées, mais moins que *Normale* : l'image suivante est devinée, pas calculée entre deux
  vraies images. Mesuré sur 20 moments d'enregistrements de jeu à 60 images/s (joués à la souris),
  jamais utilisés pour la régler : 1,9 dB plus proche de la vraie image que l'image figée en
  moyenne, moins bonne une fois (de 0,25 dB). Délai : moins de 0,5 ms de plus que sans images
  générées, contre ≈ 34 ms en *Normale*. Le journal indique chaque minute quelle part du mouvement a
  été bien devinée. RIFE y travaille en 640 × 360, pour finir avant l'image suivante.
- **Fluidité** (onglet Fluidité) : *Normale* ou *Max*. En Max, chaque image attend une image de plus
  (≈ 50 ms au lieu de 33, le son suit). Quand le jeu envoie une image en retard (elle reste 3 images
  au lieu de 2, environ une fois par seconde dans certains jeux), PassView ne la montre plus deux
  fois : RIFE calcule deux images, au tiers et aux deux tiers. RIFE a aussi deux images de temps au
  lieu d'une pour chaque image calculée, ce qui aide la précision Haute.
- **Caméra très rapide** : quand tout le décor glisse de plus de ≈ 250 pixels d'une image du jeu à
  la suivante (un demi-tour express), RIFE calcule cette image à mi-taille (480 × 270), où il suit
  ces grands mouvements. Avant, l'image se déchirait (mesuré sur une photo qui défile : 8 % de
  pixels faux à 320 pixels par image, 49 % à 480 ; maintenant 3 % et 12 %). En dessous, rien ne change.
- Les changements de plan sont détectés : pas de mélange entre deux scènes.
- Marche aussi avec les cartes qui envoient du MJPEG (images compressées).
- Limites : autour des objets très rapides ou qui en cachent d'autres, de petits halos peuvent
  apparaître, et les textures fines qui défilent vite sont un peu plus floues.
- **Caméra virtuelle (OBS)** : par défaut elle reçoit les vraies images, sans calcul ni retard. Pour
  streamer ou enregistrer en 60 images/s fluides, choisis le mode **Stream**, ou active
  **Réglages › OBS › « Images générées dans la caméra »** : OBS reçoit alors exactement ce que tu vois (33 ms de retard sur le
  flux, sans importance pour un stream).
- L'overlay F3 indique si la génération est active, combien d'images ont été calculées et le temps
  de calcul de RIFE.

#### Comment marche la Prédiction

<p align="center"><img src="docs/images/prediction-fr.svg" width="860" alt="Schéma : l'image B part à
l'écran tout de suite ; l'image suivante est devinée en trois couches : le décor glisse, ce qui est devant
glisse à part, l'affichage du jeu reste en place"></p>

- Chaque image du jeu part à l'écran **dès qu'elle arrive**. Pendant qu'elle s'affiche, l'IA mesure le
  mouvement depuis l'image d'avant, et PassView en déduit l'image suivante.
- Le décor glisse, ce qui est devant glisse à part, et **l'affichage du jeu ne bouge pas**. Cet
  affichage (carte, textes, viseur), PassView l'apprend tout seul en quelques dixièmes de seconde :
  c'est ce qui reste au même endroit pendant que le décor défile, même quand on voit le décor à travers.
- S'il se trompe (un virage brusque), c'est pour une image seulement : la vraie arrive juste après.

### Dépannage

| Problème | Solution |
|---|---|
| « Aucune carte de capture détectée » | Rebranche la carte, de préférence sur un port USB 3 à l'arrière du PC. Évite les hubs. |
| « Pas de signal » | Allume la console. Vérifie le câble HDMI. **Désactive le HDCP** dans les paramètres de la console (Xbox : Paramètres → Général → Options TV et affichage → Fidélité vidéo et overscan → *Autoriser HDCP* décoché ; PS5 : Paramètres → Système → HDMI → *Activer HDCP* désactivé). |
| « Carte utilisée par une autre application » | Ferme OBS/Discord/l'appli Caméra s'ils ouvrent la carte directement. Dans OBS, utilise `PassView Camera`, pas la carte. |
| Pas de `PassView Camera` dans OBS | Réglages → OBS → *Installer*. Redémarre OBS. Si l'application tourne sous un autre compte ou en administrateur : *Installer pour tous les comptes (admin)*. |
| OBS affiche « Pas de signal » alors que PassView joue | Vérifie que « Envoyer l'image » est activé (bouton caméra de la barre). |
| Pas de son | Vérifie le réglage Audio. Windows : **Paramètres → Confidentialité et sécurité → Microphone → Autoriser les applications de bureau** doit être activé (l'entrée de la carte est vue comme un micro). |
| Couleurs délavées / trop contrastées | Réglages → Image → Plage de couleurs. |
| Image saccadée | Mets la carte en 1080p60 (pas 4K30). Si la carte n'offre que du MJPEG, essaie « Décodeur MJPEG : Media Foundation ». |
| Image un peu pixelisée (petits carrés) | La carte est en USB 2.0 et compresse l'image : laisse « Nettoyer la compression » activé. Une carte USB 3, branchée sur un port USB 3, envoie l'image sans compression. |
| « Media Foundation n'est pas disponible » | Windows « N » : installe le *Media Feature Pack* (Paramètres → Applications → Fonctionnalités facultatives). |

Fichiers utiles :

- Réglages : `%APPDATA%\PassView\settings.json`
- Journal : `%APPDATA%\PassView\logs\passview.log` (bouton « Ouvrir le dossier des journaux » dans les réglages).
  Pendant que la vidéo passe, une ligne de bilan par minute : images reçues, VSync, images générées
  (combien en retard) : de quoi comprendre une saccade.
- Mesures exportées : `%APPDATA%\PassView\mesures\`
- Caméra virtuelle (compte courant) : `%LOCALAPPDATA%\PassView\camera\`

### Désinstaller

Réglages → OBS → **Désinstaller la caméra virtuelle**, ferme PassView, puis supprime son
dossier et `%APPDATA%\PassView`. PassView n'écrit rien d'autre sur ton PC.

### Ligne de commande

```
PassView.exe [--device <nom>] [--mode 1920x1080@60[:nv12|yuy2|mjpeg]] [--fullscreen] [--vsync] [--stats]
             [--list-modes] [--run-seconds N] [--mjpeg-decoder turbo|mf] [--frame-gen on|off]
             [--camera-install user|machine [nom]] [--camera-uninstall user|machine]
             [--test-source <motif>] [--test-mjpeg | --test-mjpeg-noisy] [--test-jpeg-dir <dossier>]
             [--nettoyage on|off]
```

`--run-seconds 10` mesure la latence pendant 10 s, écrit un résumé dans le journal et exporte un CSV.

`--frame-gen on` (ou `off`) active les images générées pour ce lancement seulement,
sans toucher aux réglages enregistrés.

`--test-source` remplace la carte par une fausse source qui imite un jeu (pour tester sans console) :
`2` = jeu à 30 images/s, `1` = 60, `2,3` = 24, `fixe` = image fixe ; plusieurs segments de 6 s
séparés par `/`, par exemple `--test-source 2/1/fixe/2`. Les réglages ne sont pas enregistrés.

---

## English

### What PassView does

A USB HDMI capture card can only be opened by **one** application at a time. PassView opens it once and:

- shows it in a **game window** (windowed or fullscreen) with **zero added latency**;
- sends the same picture to a **virtual camera, "PassView Camera"**, for OBS, Discord, Teams…;
- plays the card's **audio** on your headset or speakers, with volume and mute.

Works with any console and any UVC (driverless) capture card.

### Highlights

- **No added latency**: each frame is presented as soon as it arrives (no queue, VSync off by default,
  flip model with tearing). Measured: **≈ 0.8 ms** from frame arrival to present, with the virtual
  camera running. Press F3 to see it live.
- **Virtual camera** without admin rights, can be renamed, shows a "No signal" picture when PassView
  is closed. OBS can be started before or after PassView.
- **Audio** with a queue capped at 40 ms so it stays in sync.
- **Recovers by itself**: card unplugged/replugged, sleep/resume, resolution change, console restart.
- A clean UI that **gets out of the way** while you play, with three one-click **modes** (Réactif,
  Fluide, Stream) and the delay of each option shown next to it.
- **Keeps the screen on** while the console's picture is shown, even if you never touch the PC.
- **Generated frames (option)**: a game running at 30 fps is shown at 60 fps; PassView computes the
  in-between picture on the GPU with the RIFE neural network. Off by default (see below).
- **Sharpness (option)**: AMD FidelityFX CAS on screen, generated frames included (Settings ›
  Image › Netteté). About 0.1 ms of GPU work, no added latency. The virtual camera gets the
  original picture.
- **JPEG cleanup (on by default, shown only for cards that send JPEG)**: a USB 2.0 card cannot carry 1080p60 uncompressed, so it sends
  JPEG; the NV12 it seems to offer is Windows decoding that JPEG. PassView takes the card's JPEG itself,
  decodes it on the GPU and removes its 8x8 squares and ringing there (≈ 1 ms) without
  moving away from what the card sent (Settings › Image › Nettoyer la compression). No effect on cards
  that send uncompressed pictures.

### Install

1. Download `PassView-vX.Y.Z-win64.zip` from [Releases](https://github.com/Sc4ros/passview-capture/releases/latest).
2. Unzip it anywhere and keep **`PassView.exe` and `PassViewCamera.dll` together**.
3. Run `PassView.exe`. If SmartScreen says "Windows protected your PC" (the exe is not signed), click
   **More info → Run anyway**.
4. Plug in your card. Click **C'est parti**: the virtual camera is registered for your Windows account
   (no UAC prompt).

Requirements: Windows 10/11 x64, a Direct3D 11 GPU (and Vulkan for generated frames).
The interface is in French.

### Shortcuts

| Key | Action |
|---|---|
| F11, double-click, Alt+Enter | Fullscreen |
| Esc | Close settings / leave fullscreen |
| M | Mute / unmute |
| F3 | Latency overlay |
| V | VSync (off by default = lowest latency) |
| G | Generated frames 30 → 60 fps (off by default) |
| Ctrl+, | Settings |

### Generated frames (30 → 60 fps)

For games locked at 30 fps on a 60 Hz screen. Over HDMI the console still sends 60 frames per second,
each game picture twice. With the option on (the Fluide mode, Settings › Fluidité, or G), PassView spots the copies and
replaces them with a picture computed halfway between two game pictures.

The middle picture is computed by the [RIFE](https://github.com/hzwer/Practical-RIFE) v4.22 lite neural
network, made for frame interpolation. It estimates motion on a reduced picture (960 × 540), then
PassView builds the middle picture at full resolution, with a sharp (Catmull-Rom) filter wherever
the estimated motion is reliable. Needs a Vulkan GPU (any recent AMD, NVIDIA or
Intel GPU): without one, the Fluidité tab says so and frames go through unchanged. A middle picture that is
not ready in time is replaced by the real one (never a wait).

- **Cost: ≈ 33 ms of extra latency** (two frames at 60 Hz), because the next picture is needed to
  compute the middle one and the network needs ≈ 10-15 ms per frame on a recent GPU (≈ 13 ms on a Radeon RX 9060 XT). That is why it is
  off by default.
- **It only engages for 30 fps games** (or lower: 20-25 fps get smoothed too), within about a tenth
  of a second. 40, 45 or 60 fps games, still screens: nothing is computed or delayed. While idle the
  option costs about 0.1 ms. Scene cuts are detected. Works with MJPEG cards too. Each start or stop
  moves the picture by 33 ms, so once on it does not stop for a moment without motion (under 5 s)
  or when the game runs faster than 30 fps for less than 2 seconds, and after a stretch at 60 fps (a fluid menu) the 30 fps
  rhythm must last half a second before it starts again.
- **Text and HUD stay sharp**: fixed elements drawn over the game (score, ammo, subtitles, names)
  are recognised after 2-3 pictures and no longer move with the scene scrolling behind them.
- **Motion precision** (Fluidité tab): *Normale* (960 × 540) or *Haute* (1088 × 612). Haute gets small
  objects and fine motion more right, with no extra latency, but the GPU works ≈ 20% more (≈ 15 ms
  instead of 13 on an RX 9060 XT). When the GPU is too busy, PassView uses Normale for a minute,
  then tries Haute again by itself.
- **Prédiction** (Fluidité tab, experimental): **no delay**. Each game picture is shown the moment
  it arrives, and the next frame is guessed: PassView pushes the picture a little further along the
  motion the network just measured. The scenery is pushed apart from what stands in front of it (a
  character, a weapon, a car) and from the game's display, so that their outlines stay sharp; at the
  screen's edge, where new scenery comes in, the picture is drawn out a little rather than smeared.
  Maps, text and counters are remembered from one picture to the next and stay in place, letters
  included (see the drawing below): on a recorded game, the mini-map stays whole in 349 guessed frames
  out of 350, and less than 4 % of a see-through HUD's letters move.
  Where the motion turns, reverses or nearly stops, the real picture stays. It is smoother than no
  generated frames, but less than *Normale*: the next picture is guessed, not computed between two
  real ones. Measured on 20 moments of 60 fps game recordings (played with a mouse), never used to
  tune it: 1.9 dB closer to the true picture than the frozen one on average, worse once (by
  0.25 dB). Delay: less than 0.5 ms more than without generated frames, against ≈ 34 ms in
  *Normale*. The log says every minute how much of the motion was guessed right. RIFE works at
  640 × 360 there, to finish before the next frame.
- **Smoothness** (Fluidité tab): *Normale* or *Max*. In Max, each picture waits one more frame (≈ 50 ms
  instead of 33, the sound follows). When the game sends a picture late (it stays 3 frames instead
  of 2, about once a second in some games), PassView no longer shows it twice: RIFE computes two
  pictures, at one third and two thirds. RIFE also gets two frames instead of one for each picture
  it computes, which helps Haute precision.
- **Very fast camera**: when the whole scene slides more than ≈ 250 pixels from one game picture to
  the next (a very quick turn), RIFE computes that picture at half size (480 × 270), where it
  follows such large motion. Before, the picture tore apart (measured on a sliding photo: 8% wrong
  pixels at 320 pixels a picture, 49% at 480; now 3% and 12%). Below that, nothing changes.
- **Sound follows the picture**: while pictures are computed, the card's sound is delayed by the same
  33 ms, and undelayed again in standby. The change is eased in (the sound plays 2% slower or
  faster for 1-2 s): no gap, no skip.
- **Update check** (Settings › Advanced, on by default): at startup PassView asks GitHub whether a
  newer release exists, and sends nothing else. If so, a dot shows on the settings button and a
  button opens the download page.
- Limits: small halos may show around very fast or overlapping objects, and fine textures scrolling
  fast are a little blurrier.
- **Virtual camera (OBS)**: by default it receives the real frames, unchanged and undelayed. To stream
  or record at a smooth 60 fps, pick the **Stream** mode, or turn on **Settings › OBS › "Images générées dans
  la caméra"**:
  OBS then gets exactly what you see (33 ms of delay on the feed).

#### How Prediction works

<p align="center"><img src="docs/images/prediction-en.svg" width="860" alt="Drawing: picture B goes on
screen at once; the next frame is guessed in three layers: the scenery slides, what stands in front slides
on its own, the game's display stays in place"></p>

- Each game picture goes on screen **the moment it arrives**. While it is shown, the AI measures the
  motion since the picture before, and PassView works out the next frame from it.
- The scenery slides, what stands in front slides on its own, and **the game's display stays put**.
  PassView learns that display by itself within a few tenths of a second: it is what stays at the same
  place while the scenery scrolls by, even when the scenery shows through it.
- When it guesses wrong (a sudden turn), it is for one frame only: the real picture comes right after.

### OBS guide

**Video**: *Sources → + → Video Capture Device* → device **`PassView Camera`** (or the name you set).
Keep the default 1920 × 1080. Do not add the capture card itself: PassView already has it open.
When PassView is closed or paused, OBS shows a "PassView — No signal" picture.

**Audio**: the virtual camera carries video only. Add *Sources → + → Audio Input Capture* and pick the
card's own audio input ("Digital Audio Interface (…)" or similar). Several apps can read it at the same
time. If the sound is slightly ahead of the picture in your stream, set *Advanced Audio Properties →
Sync Offset* to 0–50 ms. Leave OBS audio monitoring off (PassView already plays it).

### Troubleshooting

| Problem | Fix |
|---|---|
| "No capture card detected" | Replug the card, preferably into a rear USB 3 port, no hub. |
| "No signal" | Turn the console on, check the HDMI cable, **disable HDCP** in the console settings. |
| "Card used by another application" | Close any app that opens the card directly. In OBS use `PassView Camera`, not the card. |
| No `PassView Camera` in OBS | Settings → OBS → *Install*, restart OBS. For apps running as another user or elevated: *Install for all accounts (admin)*. |
| No sound | Check the Audio settings and *Settings → Privacy & security → Microphone → Let desktop apps access your microphone*. |
| Washed-out or too strong colours | Settings → Image → Plage de couleurs. |
| Slightly blocky picture | The card is on USB 2.0 and compresses the picture: keep "Nettoyer la compression" on. A USB 3 card on a USB 3 port sends it uncompressed. |
| "Media Foundation is not available" | Windows "N" editions: install the *Media Feature Pack*. |

Settings: `%APPDATA%\PassView\settings.json` · log: `%APPDATA%\PassView\logs\passview.log` (one summary
line a minute while video flows: frames received, VSync, generated frames and how many were late) ·
camera DLL: `%LOCALAPPDATA%\PassView\camera\`.

**Uninstall**: Settings → OBS → *Uninstall*, close PassView, delete its folder and
`%APPDATA%\PassView`.

---

## Build from source

Requirements: Visual Studio 2022 or 2026 (or Build Tools) with the C++ workload, CMake ≥ 3.25,
[vcpkg](https://github.com/microsoft/vcpkg) with `VCPKG_ROOT` set.

```powershell
cmake --preset win64
cmake --build --preset release
.\build\Release\PassView.exe
```

With Visual Studio 2026, use the `win64-vs2026` and `release-vs2026` presets instead.

Dependencies (static, through vcpkg): Dear ImGui, libjpeg-turbo, nanosvg, nlohmann-json, ncnn with
Vulkan (built without OpenMP through the overlay port in `vcpkg-ports/ncnn`, so the first build takes
longer). The RIFE model (`third_party/rife`, about 10 MB) is embedded in `PassView.exe`.
`tools/camtest` is a small DirectShow client used to check the virtual camera:
`camtest --list`, `camtest "PassView Camera" 5 out.bmp`.
`tools/fgtest` checks frame generation offline on a synthetic 30 fps scene (moving background,
moving object, static HUD and text, scene cut) and prints the quality (PSNR) against the true middle
picture: `fgtest <background.jpg> <cut.jpg> <output folder> [w=1920 h=1080 speed=1 savek=N]`;
`fgtest pair <folder>` interpolates `previous.ppm` and `next.ppm` from a folder.
`PassView --test-source 2` replaces the card with a synthetic one sending a 30 fps game at 60 Hz
(`1` = 60 fps, `2,3` = 24 fps, `fixe` = still, segments separated by `/`; `--test-mjpeg`,
`--test-mjpeg-noisy`), to test the whole app, virtual camera included, without a console.
`camtest "PassView Camera" 3 out.bmp 30` saves the last 30 consecutive camera frames.

### How it works (short)

- **Capture**: Media Foundation Source Reader in asynchronous low-latency mode; NV12/YUY2 frames go
  straight to the GPU. MJPEG with a restart marker every few MCUs (USB 2.0 cards) is decoded on the GPU:
  the CPU only finds where each restart interval starts, one GPU thread decodes each interval's Huffman
  codes and libjpeg-turbo's own integer inverse DCT (jidctint.c) runs in a compute shader, so the
  planes are byte for byte libjpeg-turbo's, about 1 ms sooner. Other MJPEG (and any damaged frame) is
  decoded with libjpeg-turbo, in bands on several threads when the card puts restart markers in its
  JPEG (each band is then a JPEG of its own: same bytes as a one-thread decode). The USB link speed is read from the hub: on USB 2.0, an NV12/YUY2 mode bigger than the link
  can carry is Windows' decode of the card's MJPEG, so the MJPEG mode is taken instead.
- **Display**: Direct3D 11 flip-discard swap chain with tearing and a frame-latency waitable object;
  YUV → RGB in a pixel shader (half-resolution colour is rebuilt from each pixel's brightness, so
  coloured edges stay sharp); decoded MJPEG is first cleaned by a compute shader (DCT thresholding on
  shifted grids, then each coefficient kept within half of the card's quantization step of the decoded
  one); presented the moment a frame arrives.
- **Virtual camera**: a DirectShow source filter (`PassViewCamera.dll`) built on
  [Softcam](https://github.com/tshino/softcam). After `Present`, a compute shader packs the frame to
  BGR24; a separate thread reads it back and writes it to shared memory, so the game window never waits.
  No GPU work at all when no application reads the camera.
- **Generated frames** (optional): repeated frames are found with a sparse luma signature computed
  during upload. The picture is shrunk to 960 × 540 straight into RIFE's input format (fp16 planes), read back and
  run through RIFE with ncnn + Vulkan on a separate thread, in one GPU submission (≈ 9 ms on an
  RX 9060 XT); the network stops before its last layer, and a D3D11 compute shader applies its
  motion vectors and mask to the full-resolution pictures. Two frames of delay leave RIFE a whole
  capture frame to finish. A per-pixel "still overlay" score (unchanged pixel with detail while the
  scene around it changes or RIFE moves it, kept across pictures, reset on change) keeps text and
  HUD in place and stops scene pixels from sampling them.
- **Prediction**: RIFE at 640 × 360 gives the motion between the two newest pictures; a CPU pass sorts
  it into the camera's motion and what stands in front, and compute shaders push the newest picture
  half a step further, layer by layer. Two long averages find the game's display: what a pixel has
  more than its surroundings (the scenery averages out, letters stay), and whether a place is better
  explained in place than moved with the scenery (maps). It then stays in place, to the pixel.
- **Audio**: WASAPI shared mode, event-driven capture → render, queue capped at 40 ms.

## Licence

MIT — see [LICENSE](LICENSE). Third-party components and their licences:
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
