# Kiosk pages on the kiosk model

Feature key `render.kiosk_model`. It changes only what the editor draws, never the map.

- The viewport draws each lobby kiosk page (an Override screen with no model, on an object with no model of its own)
  on the kiosk's screen model, under the page object's frame, instead of the curved strip. The model is the one this
  level's own stock screens of the same texture use; a level without one keeps the strip.
- Nothing to set: there is no op for it. No read reports what the viewport draws for an object, and `scene` reads the
  document, so it cannot tell a page drawn on the kiosk model from one on the strip.
