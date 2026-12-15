# Mouse Battery

Affiche le pourcentage de batterie d'une **Logitech G Pro X Superlight** directement dans
l'icône de la barre des tâches Windows.

- **Ultra léger** : exécutable d'environ 10 Ko, environ 0,1 Mo de RAM.
- **Sans G HUB** : l'app interroge la souris elle-même via le protocole HID++ de Logitech,
  à travers le récepteur Lightspeed ou le câble USB.
- **Couleurs** : chiffre normal, **vert** en charge, **rouge** sous 20 %, `--` si la souris
  est éteinte ou en veille.
- **Clic gauche** : actualiser. **Clic droit** : actualiser, lancer au démarrage, quitter.

## Compiler

Il faut [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw) :

```bat
winget install MartinStorsjo.LLVM-MinGW.UCRT
build.bat
```

Le script produit `MouseBattery.exe`.

## Afficher l'icône sur la barre des tâches

Sous Windows 11, une nouvelle icône arrive dans le menu caché (flèche **^**). Pour l'avoir
toujours visible, glisse-la à côté de l'horloge, ou active-la dans *Paramètres → Barre des
tâches → Autres icônes de la barre d'état système*.

## Comment ça marche

1. L'app cherche un récepteur Lightspeed ou une Superlight en USB (identifiant Logitech `046D`).
2. Elle ouvre son canal HID++ et repère la fonction batterie de la souris :
   `0x1004` (pourcentage), `0x1001` (tension convertie en %) ou `0x1000`.
3. Elle relit la batterie toutes les 60 s (toutes les 15 s si la souris ne répond pas),
   redessine l'icône, puis rend sa mémoire inutilisée à Windows.
