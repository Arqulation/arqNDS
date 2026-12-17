-- Shows the frame count and the pen's place over the top screen, and holds A for the first
-- 30 frames after the game starts.
emu.oninput(function()
  if emu.frame() < 30 then
    input.set({ a = true })
  end
end)

emu.onframe(function()
  local i = input.get()
  gui.rect("top", 1, 1, 90, 15, 0xA0000000, true)
  gui.text("top", 3, 3, "FRAME " .. emu.frame(), 0xFFFF00)
  if i.touch then
    gui.text("top", 3, 9, string.format("PEN %d,%d", i.touchx, i.touchy), 0x80FF80)
  end
end)
