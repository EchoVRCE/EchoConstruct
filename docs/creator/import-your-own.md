# Bring in your own models, pictures and sounds

You get: your own files in the map. They go inside the exported map, so players don't need them.

Only use files you have the right to share.

## Import a file

1. Click **Import** at the right end of the **Library**.
2. Pick a file. You can also drop files anywhere on the editor. Several at once are fine.
3. Check the name and the size.
4. Click **Add to my map**.
5. Find it again later under **Mine** (models) or **Sounds** in the Library.

A new model shows in the map at once. Until you click **Finish lighting** it gets a simple light, so it can look darker or flatter than
it will in the end.

## Models

The editor reads `.glb`, `.gltf` and `.obj` files. It also reads `.blend` and `.fbx` when Blender is installed.

**Solid shape** decides what players bump into:

- **Exact (every face)** follows every surface. Use it for rooms and ramps.
- **Simplified** is lighter and keeps doorways open. Thin details can disappear.
- **Tight wrap** wraps the model like foil. Doorways and hollows are filled in.
- **Box**, **Sphere** and **Capsule** are the lightest. They are right for crates, balls and posts.

To let players pass through, place the model first. Then set **What it stops** to **Nothing** under **Behaviour** in **Details**.

Is the model big and heavy? See [Use simpler models far away](detail-levels.md).

If you change the file in your 3D program, right-click it under **Mine** and choose **Read the file again**. Your placed copies stay
where they are.

## Pictures

The editor reads `.png`, `.jpg`, `.bmp`, `.tif`, `.gif`, `.tga`, `.hdr` and `.dds` files. There are three ways to use one:

- **As a sign**: import it like a model. It becomes a flat panel you can see from both sides. Set its height, and whether it
  glows by itself.
- **On an object**: under **Look** in **Details**, click **Open Materials**. Find the picture you want to change and click
  **Replace...**. For several layers, click **Paint**.
- **On a screen**: see [Put text and scores on screens](screens.md).

## Sounds

The editor reads `.wav` files that aren't compressed, mono or stereo.

1. Save your map once, if you haven't yet.
2. Import the sound.
3. Drag it from **Sounds** in the Library to the place it should come from.
4. In **Details**, set how far away players can hear it. You can also drag the ring around it in the map.

For music that starts with the map, open **Map settings**, then **Sound**, and pick a sound beside **Music**. Music
hasn't been tried in the game yet.

## What can go wrong

- **The model is grey.** Its picture wasn't next to the file. Put it there and import again.
- **The model is huge or tiny.** Type its size in the Import window, such as `3 m`, or later under **Position and size**.
- **A character doesn't move.** A model with a skeleton comes in as a fixed shape, in the pose of its file. For another pose, change it in
  your 3D program and import again.
- **The sound is refused.** Save it again as a plain, uncompressed `.wav`.
- **I can't hear a sound in the editor.** The editor can't play sounds. Use **Play**.
- **Nobody hears it in the game.** The distance is too small. Make it bigger.
