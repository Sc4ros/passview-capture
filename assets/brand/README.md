# PassView — guide d'utilisation du logo

## L'idée
Un signal arrive par la gauche, traverse un nœud et se divise en deux sorties : l'écran de jeu et la caméra virtuelle. Une entrée, deux sorties, rien de plus.

## Construction
- Grille de 256 × 256, trait constant (22 unités avant mise à l'échelle), extrémités arrondies.
- Chaque branche est un S formé de deux arcs de cercle tangents (même rayon). Elle part à l'horizontale et finit à l'horizontale.
- Le nœud central et les deux points terminaux sont des cercles pleins, légèrement plus épais que le trait.
- Les fichiers sont en formes pleines (aucun contour, aucun texte vivant). Le mot « PassView » est en Inter SemiBold (licence libre OFL), vectorisé.

## Couleurs
| Rôle | HEX | RGB |
|---|---|---|
| Violet électrique (accent) | `#7C5CFF` | 124, 92, 255 |
| Fond sombre | `#0F1117` | 15, 17, 23 |
| Blanc | `#FFFFFF` | 255, 255, 255 |

- Le violet sur `#0F1117` et le blanc sur violet ont un contraste de 4,3:1. C'est très bien pour un logo ou une icône, mais limite pour du petit texte. Dans l'interface, écris le texte en blanc.
- Une seule couleur d'accent. Pas de dégradé, pas d'ombre, pas de vert.

## Versions
| Usage | Fichier |
|---|---|
| Symbole principal | `symbole/passview-symbole-violet.svg` |
| Sur fond sombre ou photo | `symbole/passview-symbole-blanc.svg` |
| Impression une couleur | `symbole/passview-symbole-noir.svg` |
| 16–32 px (barre des tâches, favicon) | `symbole/passview-symbole-petite-taille-*.svg` |
| Horizontal sur fond sombre | `horizontal/passview-horizontal-violet-blanc.svg` (ou `-sur-sombre` avec le fond) |
| Horizontal sur fond clair | `horizontal/passview-horizontal-sur-clair.svg` |
| Empilé | `empile/…` |
| Icône Windows | `icone-appli/passview.ico` (16 à 256 px) |
| Web / README | `web/` (favicon.ico, favicon.svg, icônes PWA, `head-snippet.html`) |

## Zone de protection
Autour du logo, garde un espace vide au moins égal au **diamètre d'un point terminal**. Aucun texte ni bord d'écran ne doit y entrer.

## Tailles minimales
- Symbole : 16 px avec la version petite taille, 32 px avec la version principale.
- Logo horizontal : 24 px de haut à l'écran.

## À ne pas faire
- Changer la couleur, ajouter un dégradé, une ombre, un contour ou un effet 3D.
- Déformer, incliner ou retourner le symbole (les branches s'ouvrent toujours vers la droite).
- Recomposer le mot avec une autre police ou modifier l'espacement entre le symbole et le texte.
- Mettre le violet sur un fond moyen ou chargé : passe à la version blanche.
- Ajouter une manette, une console ou un cadenas au symbole.

## À savoir
- Je ne peux pas garantir que le logo est libre de droits de marque. Si tu commercialises PassView, fais une recherche d'antériorité (INPI, EUIPO) et une recherche d'image inversée.
- Pour une utilisation à l'écran, les SVG et PNG suffisent. Pour l'impression, ouvre les SVG dans Inkscape ou Illustrator pour les exporter en PDF.
