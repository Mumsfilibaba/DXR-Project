# MaterialX libraries

The node definition libraries of [MaterialX](https://github.com/AcademySoftwareFoundation/MaterialX) 1.39.4, as its `libraries` folder has them at the `v1.39.4` tag, without the shader generators' source code (the `gen*` and `mdl` folders). Licensed under the Apache License 2.0; see `LICENSE`.

The importer reads them when it converts MaterialX materials, from `.mtlx` files and from MaterialX networks in USD. It uses them for the node definitions nodes are matched to, the defaults of inputs a material leaves unset, and the node graphs nodes such as `gltf_image`, `tiledimage` and `UsdUVTexture` are implemented by.
