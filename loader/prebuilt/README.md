`EvrMapLoader.dll` is the finished map loader that goes into the release: the same file we offer to EVR-Runtime, and the one that ran in
Echo VR. Its source is in `loader/plugin`; its SHA-256 is in `EvrMapLoader.dll.sha256`, and the build stops when the two don't fit.
Replace both files together, after the new loader ran in the game.
