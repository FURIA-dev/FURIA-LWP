# Example models

Three point clouds for the wallpaper (`.points2`, the game's ship format), made with
`convert_model.py` from freely licensed models. The Android APK ships them as its
built-in examples (`android/build-apk.sh`); on Windows, copy them into a folder under
`models/`.

**These three files keep their own licences. They are not under the repository's 0BSD.**

| File | What it is | Author | Licence | Source model | Made with |
|---|---|---|---|---|---|
| `3dbenchy.points2` | 3DBenchy, the 3D-printing test boat | Creative Tools | public domain | `3DBenchy.stl`, https://www.3dbenchy.com | `python convert_model.py 3DBenchy.stl -o 3dbenchy.points2` |
| `spot.points2` | Spot, the cow | Keenan Crane | CC0 (public domain) | `spot_triangulated.obj` in Spot's archive, https://www.cs.cmu.edu/~kmcrane/Projects/ModelRepository/ | `python convert_model.py spot_triangulated.obj --flip -o spot.points2` |
| `suzanne.points2` | Suzanne, Blender's monkey head | Willem-Paul van Overbruggen, from Blender | GPL v2 or later | Blender's Suzanne primitive (`bmo_primitive.cc`), https://www.blender.org | `python convert_model.py suzanne.obj --up z --front -y -o suzanne.points2` |

Each command reproduces the shipped file byte for byte from these sources (SHA-256):

- `3DBenchy.stl`: `6ab57f1c3f8e86bc3cbd302c6fa6270acf06277c6335454e922419c25d42e97e`
- `spot_triangulated.obj`: `0738b5e8608fed74e5e8c7aa8dd0af97b4b74f9f6cbf7aac84cd7e40b2e44a75`
- `suzanne.obj` (507 vertices, 500 faces, written from the primitive's table in
  `bmo_primitive.cc`, not exported from Blender):
  `fa846704b78339211049034acbf9cf2070040422adab5457085e78b766f2bd37`

Another copy or export of a model (other vertex order, precision or format) converts
to a different, equally valid cloud.
