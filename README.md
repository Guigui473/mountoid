<p align="center">
  <img src="app/Resources/AppIcon.iconset/icon_128x128@2x.png" width="128" alt="Mountoid">
</p>

<h1 align="center">Mountoid</h1>

<p align="center">
  <b>Branchez un téléphone Android sur un Mac : il s'ouvre dans le Finder comme une clé USB.</b><br>
  Libre (GPL-3.0), gratuit, sans abonnement. — <a href="#english">English below</a>
</p>

---

## Pourquoi

macOS ne sait pas lire le protocole **MTP** qu'utilisent tous les téléphones Android
pour le « Transfert de fichiers ». Google a retiré *Android File Transfer*, et les
alternatives qui montent le téléphone dans le Finder sont payantes ou par abonnement.

Mountoid fait ce que macOS devrait faire tout seul :

1. vous branchez le téléphone ;
2. le téléphone apparaît dans le Finder (barre latérale, bureau, boîtes de dialogue
   *Ouvrir/Enregistrer* de toutes les applications) ;
3. vous copiez, renommez, supprimez, ouvrez les fichiers directement ;
4. vous éjectez, Mountoid vous dit quand vous pouvez débrancher.

## Fonctionnalités

- **Montage automatique au branchement**, ouverture d'une fenêtre Finder.
- **Tous les Android** (et autres appareils MTP) : liste de compatibilité de
  [libmtp](https://github.com/libmtp/libmtp) + détection générique des appareils inconnus.
- **Mémoire interne et carte SD** : un dossier par stockage.
- **Lecture à la demande** : un aperçu Quick Look ou une vidéo de 4 Go se lisent
  sans tout télécharger (lecture partielle MTP avec lecture anticipée adaptative).
- **Copie Mac → téléphone avec la vraie progression** : comme une clé USB, la barre
  de copie du Finder avance au rythme de l'envoi au téléphone, et une copie terminée
  est vraiment sur le téléphone. Un fichier copié du début à la fin part pendant
  qu'il s'écrit (`SendPartialObject` d'Android, par blocs de 4 Mo) ; sinon il part à
  la fermeture. En cas d'échec (câble arraché, téléphone plein…), le Finder affiche
  une erreur, Mountoid en donne la raison et le fichier reste à sa place sur le Mac ;
  rien n'est laissé à moitié sur le téléphone (un morceau laissé par un câble arraché
  est effacé au branchement suivant).
- **Écrasement et modification de fichiers** (MTP ne sait pas écraser : Mountoid
  envoie une copie temporaire puis l'échange avec l'original).
- **Pas de pollution du téléphone** : `.DS_Store`, `._*` et attributs étendus macOS
  restent en mémoire sur le Mac ; Spotlight n'indexe pas le téléphone.
- **Modifications faites sur le téléphone** (nouvelle photo…) visibles dans le Finder
  après quelques secondes (menu *Actualiser* pour forcer).
- **Téléphone verrouillé** : notification « Déverrouillez… », montage dès le
  déverrouillage.
- **Mode « Recharge » au branchement** : conseil affiché, ou bascule automatique en
  *Transfert de fichiers* si le débogage USB est activé et `adb` installé.
- Libère automatiquement le téléphone de *Transfert d'images* (qui le bloque souvent).
- Interface en français ou en anglais selon la langue du système.

## Installation

### Pré-requis

- macOS 13 ou plus récent (recommandé : macOS 15.4+ pour le moteur FSKit, sans
  extension noyau).
- [macFUSE](https://macfuse.github.io) 5.x (gratuit). Sur macOS 15.4+, aucune
  réduction de la sécurité n'est nécessaire : activez seulement l'extension dans
  *Réglages Système → Général → Ouverture et extensions → Extensions du système de
  fichiers → macFUSE*.

### Depuis les sources (recommandé)

```bash
git clone https://github.com/Guigui473/mountoid.git
cd mountoid
./scripts/install.sh
```

Le script installe les dépendances avec Homebrew (`libusb`, `pkg-config`, `macfuse`),
compile, copie `Mountoid.app` dans `/Applications` et le lance. Mountoid s'ajoute
aux éléments ouverts à la connexion (désactivable dans son menu : double-clic sur
Mountoid dans Applications).

### Depuis une version publiée

Téléchargez `Mountoid-<version>-arm64.zip` dans les *Releases*, décompressez, placez
`Mountoid.app` dans `/Applications`. L'application n'est pas notariée par Apple :
au premier lancement, faites *clic droit → Ouvrir*, ou :

```bash
xattr -dr com.apple.quarantine /Applications/Mountoid.app
```

## Réglage du téléphone (une seule fois)

Android démarre en mode « Recharge uniquement » à chaque branchement. Pour qu'il
passe directement en *Transfert de fichiers* :

1. *Paramètres → À propos du téléphone* : touchez 7 fois *Numéro de build* (ou
   *Version de MIUI/HyperOS*, *Version One UI*…) pour activer les options pour les
   développeurs.
2. *Options pour les développeurs → Configuration USB par défaut* →
   **Transfert de fichiers**.

Au premier branchement sur un Mac, déverrouillez le téléphone et acceptez l'accès aux
données s'il le demande.

> Certains constructeurs remettent ce réglage à zéro. Dans ce cas, activez aussi le
> *Débogage USB*, installez `adb` (`brew install android-platform-tools`) et acceptez
> l'empreinte du Mac : Mountoid basculera le téléphone en *Transfert de fichiers*
> tout seul.

## Utilisation

| Action | Comment |
|---|---|
| Ouvrir le téléphone | Branchez-le : une fenêtre Finder s'ouvre. Il est aussi dans la barre latérale du Finder. |
| Icône sur le bureau | Le téléphone apparaît sur le bureau avec une icône de téléphone, comme une clé USB. Au premier branchement, macOS demande si Mountoid peut « contrôler le Finder » : c'est pour activer l'affichage des volumes sur le bureau (macOS range les volumes macFUSE parmi les « serveurs », masqués par défaut). |
| Copier vers / depuis le téléphone | Glisser-déposer dans le Finder, ou n'importe quelle application. |
| Éjecter | Bouton ⏏ du Finder, comme une clé USB. |
| Voir l'avancement d'une copie | Dans la fenêtre de copie du Finder, dans les deux sens. |
| Supprimer | Pas de Corbeille sur le téléphone : le Finder avertit et propose « Supprimer immédiatement ». |
| Réglages, journal, quitter | Mountoid n'a pas d'icône (il vit dans le Finder) : double-cliquez sur Mountoid dans Applications, son menu s'affiche sous le pointeur. |
| Fichiers non envoyés | Cas rare (envoi impossible une fois la copie terminée) : menu de Mountoid → *Fichiers non envoyés…* |
| Problème | Menu de Mountoid → *Journal…* (`~/Library/Logs/Mountoid/helper.log`). |

## Limites (honnêtement)

- **Ce n'est pas un vrai stockage de masse USB.** Depuis Android 4, la mémoire interne
  ne peut pas être prêtée à l'ordinateur au niveau bloc (Android l'utilise en
  permanence). Tout passe par MTP ; Mountoid le traduit en volume Finder.
- **Vitesse limitée par le téléphone** : MTP est plus lent qu'une clé USB, surtout
  pour des milliers de petits fichiers.
- **Modifier une partie d'un gros fichier** déjà sur le téléphone le renvoie en entier.
- **Dates de modification** : c'est le téléphone qui les fixe à la réception.
- **Premier affichage d'un très gros dossier** (ex. `DCIM/Camera` avec 10 000 photos) :
  quelques secondes avec une seule requête ; si le téléphone la refuse, Mountoid
  interroge chaque fichier (bien plus long). Ensuite c'est instantané.
- Un seul logiciel MTP à la fois : fermez *Android File Transfer*, OpenMTP, Smart
  Switch, etc.
- Moteur FSKit : selon l'auteur de macFUSE, ses performances sont encore inférieures à
  celles de l'extension noyau (sélectionnable dans *Réglages → Moteur macFUSE*).

## Dépannage

- **Rien ne se passe au branchement** : câble de données (pas seulement de charge) ?
  Téléphone en *Transfert de fichiers* et déverrouillé ? Autre application MTP ouverte ?
- **`libusb_claim_interface() = -3` dans le journal** : un autre programme tient le
  téléphone. Le service *ptpcamerad* de macOS (Transfert d'images) s'en empare à chaque
  branchement ; Mountoid l'arrête pendant la connexion (réglage *Libérer le téléphone de
  Transfert d'images*). Fermez aussi Aperçu, Photos, Transfert d'images, Android File
  Transfer, OpenMTP, MacDroid, Smart Switch.
- **« Impossible de monter »** : vérifiez que l'extension macFUSE est activée (voir
  Pré-requis), puis rebranchez.
- **Le téléphone est vide dans le Finder** : déverrouillez-le et touchez *Autoriser*.

## Comment ça marche

```
 ┌──────────────────────┐  USB (IOKit)   ┌───────────────┐
 │ Mountoid.app        │ ─────────────▶ │ branchement   │
 │ sans icône, Finder   │                └───────────────┘
 │ (Swift, AppKit)      │  lance, 1 par téléphone
 └─────────┬────────────┘  JSON (stdout) ◀───────────┐
           ▼                                         │
 ┌──────────────────────────────────────────────┐    │
 │ mountoid-fs (C)                             │────┘
 │  libfuse3 ◀── macFUSE (FSKit / noyau) ◀── Finder
 │  arbre en cache · lecture partielle · file d'envoi
 │  libmtp ──────────────────────────────▶ téléphone (MTP)
 └──────────────────────────────────────────────┘
```

- `core/` — **mountoid-fs**, le système de fichiers (C, libmtp + libfuse3). Peut
  s'utiliser seul : `mountoid-fs list`, `mountoid-fs mount --device BUS:DEV`.
- `app/` — l'application d'arrière-plan, sans icône (Swift Package, aucune dépendance).
- `core/tests/` — 116 tests de bout en bout : un vrai montage FUSE sur un « téléphone
  simulé » qui applique les règles de MTP (pas d'écrasement, envoi en un bloc…),
  avec débranchement en plein envoi, carte SD, appareil sans lecture partielle, etc.

Choix techniques principaux :

| Problème MTP | Solution Mountoid |
|---|---|
| Pas d'écrasement d'un objet | envoi sous nom temporaire → suppression → renommage |
| Pas d'écriture partielle universelle | écriture dans l'ordre : envoi pendant la copie (`BeginEditObject` / `SendPartialObject` / `EndEditObject` d'Android, nom temporaire puis renommage) ; sinon copie locale, envoi complet à la fermeture |
| Lister tout le téléphone est très lent | listage paresseux dossier par dossier, rafraîchissement différentiel |
| Un dossier de photos = une requête par photo (Android lit chaque EXIF) | une seule requête `GetObjPropList` (profondeur 1) pour tout le dossier, avec contrôle et repli automatique |
| Lecture d'un fichier = transfert complet | `GetPartialObject` + lecture anticipée (512 Ko → 8 Mo) |
| libmtp non thread-safe | un verrou appareil + un verrou arbre (le Finder reste fluide pendant un envoi) |
| Progression du Finder fausse avec un cache d'écriture | envoi pendant l'écriture (écritures dans le désordre, en parallèle ou réécrites suivies) ; `close()` rend la main quand le fichier est sur le téléphone (variable `MOUNTOID_ASYNC_UPLOAD=1` pour l'ancien envoi en arrière-plan) |
| macFUSE éjecte le volume si une requête dure plus de 60 s | `daemon_timeout=600` (FSKit aussi depuis macFUSE 5.5) ; une fermeture n'attend jamais plus de 40 s, au-delà l'envoi continue en arrière-plan |

## Développement

```bash
# Système de fichiers + tests (Linux : apt install libusb-1.0-0-dev libfuse3-dev fuse3)
make -C core && sudo make -C core test

# Application complète (macOS)
brew install libusb pkg-config && brew install --cask macfuse
./scripts/build-app.sh          # → dist/Mountoid.app et dist/*.zip
```

L'intégration continue (GitHub Actions) exécute les tests sur Linux et construit
l'application sur macOS ; un tag `v*` publie une *Release* avec le `.zip`.

**État du projet** : première version. La couche système de fichiers est testée de bout
en bout en simulation ; les retours sur de vrais téléphones (modèle, version d'Android,
journal) sont les bienvenus dans les *Issues*.

## Licence

Mountoid est distribué sous **GPL-3.0-or-later** (voir `LICENSE`) : vous pouvez
l'utiliser, l'étudier, le modifier et le redistribuer, mais toute version dérivée doit
rester libre.

Composants tiers : [libmtp](https://github.com/libmtp/libmtp) (LGPL-2.1, source incluse dans
`core/third_party/libmtp`, compilée dans l'application) et [libusb](https://libusb.info)
(LGPL-2.1, inclus dans l'application),
[macFUSE](https://macfuse.github.io) (installé séparément, licence propre, non inclus).
Mountoid n'est affilié ni à Google, ni à Apple. Android est une marque de Google LLC.

---

<a id="english"></a>
## English

**Mountoid mounts Android phones on macOS as regular Finder volumes, automatically,
like a USB stick.** Free software (GPL-3.0), no subscription.

- Plug the phone in → a Finder window opens; the phone is in the Finder sidebar and in
  every app's Open/Save dialogs. Eject it like a disk.
- Works with any MTP device (all Android phones): libmtp's device database plus generic
  probing. Internal storage and SD card are shown as folders.
- Reads are on demand (MTP partial reads + adaptive read-ahead), so Quick Look and video
  players do not download whole files.
- Mac → phone copies show their real progress in the Finder: a file written in order is
  streamed to the phone while it is written (Android's `SendPartialObject`, 4 MB pieces),
  other writes are sent when the file is closed, and `close()` returns once the file is on
  the phone. A failed copy (unplugged, phone full…) is reported by the Finder, the file
  stays where it was on the Mac and nothing half-sent is left on the phone.
- Overwrites are emulated (MTP cannot overwrite): upload under a temporary name, delete
  the old object, rename.
- Finder litter (`.DS_Store`, `._*`, extended attributes) never reaches the phone;
  Spotlight does not crawl it.
- Locked phone, "charging only" mode, Image Capture grabbing the device: handled, with an
  optional automatic switch to *File transfer* through `adb`.

**Install**: `./scripts/install.sh` (Homebrew, builds locally, installs to
/Applications). Requires macOS 13+ and [macFUSE](https://macfuse.github.io) 5.x; on macOS
15.4+ the FSKit backend needs no kernel extension — just enable macFUSE in *System
Settings → General → Login Items & Extensions → File System Extensions*.

**Phone, once**: *Developer options → Default USB configuration → File transfer*.

**Limits**: not block-level USB mass storage (impossible on modern Android); speed is
bounded by the phone's MTP stack; editing part of a large file re-uploads it entirely.

**Hacking**: `make -C core && sudo make -C core test` (Linux FUSE end-to-end tests
against a simulated MTP phone), `./scripts/build-app.sh` on macOS.
