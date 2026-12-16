// entries: ps:PSMain=blank_drops_ps
// Stands in for the game's own raindrop pixel shader when [Glass] BlankGameDrops = true: it draws nothing at all. The plugin
// leaves the game's raindrop draws out where it sees them (FrameTracker); another plugin that draws them again by its own way
// past our hooks (TM True Realism, seen 2026-12-16: the game's drops back on the glass for a frame or a few, the "flicker")
// then draws with this shader and nothing reaches the picture. No inputs: linked with any vertex shader of the game's.
void PSMain() {
    discard;
}
