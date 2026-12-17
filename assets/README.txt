This directory intentionally does not ship item names, icons or any other extracted game content.

The Items tab accepts a locally generated catalogue:
  items.tsv        generated from your own BrgGame\Content\masters.db
  icons_atlas.png  assembled from UI icon textures exported from your own game install

Generate both files with:
  python -I tools\build_item_index.py --game "<your LET IT DIE folder>" --icons "<your icons folder>"

The builder writes items.tsv, icons_atlas.png and a README.txt here. Copy the generated items.tsv
and icons_atlas.png to <your LET IT DIE folder>\Binaries\Win64\lid_mod\ to enable icons/names in
the Items tab. These files are derived from the game's assets; do not redistribute them.
