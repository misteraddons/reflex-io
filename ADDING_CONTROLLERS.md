# Adding a controller to Adapt Modern

There are thousands of USB controllers, and you can help us support more of
them. Most of the time you don't need to write any code.

Start with what the controller does now:

| What happens | What to do |
|---|---|
| It's detected, but some buttons or sticks are wrong | [Make a map](#make-a-map) and share it |
| Nothing happens when you plug it in | [Send a debug file](#send-a-debug-file) |
| It needs something a map can't do | [Work on the code](#work-on-the-code) |

You need `Adapt.html` from the latest
[release](https://github.com/misteraddons/reflex-io/releases), opened in Chrome
or Edge, and Adapt Modern set to **DInput / MiSTer** output.

## Make a map

1. Plug the controller in. The setup screens open by themselves for a new
   controller. To redo a map, tap the right button on the adapter, pick the
   player, then **Remap DInput**.
2. **Controller style** only asks about the face buttons. For two sticks and six
   face buttons, choose **6 face buttons**.
3. Choose the shoulder buttons and triggers it has.
4. On the **TEST** screen, try the D-pad and face buttons. Press right if they're
   correct. Press left to choose again and teach every control, sticks included.
   On v1.1.0, pressing right can show **MAP FAILED**. If it does, start again and
   press left here instead.
5. Play a game or two with it.
6. In `Adapt.html`, open **Modern2USB** and choose **Export JSON** under
   **Unknown DInput Profiles**.
7. [Send us the file](https://github.com/misteraddons/reflex-io/issues/new/choose).
   It holds every map saved on your adapter, so tell us which controllers it covers.

If **Remap DInput** isn't in the menu, Adapt Modern already has its own support
for that controller, or doesn't see it. Send a debug file instead.

### Use someone else's map

Choose **Import JSON** in the same place, then unplug the controller and plug it
back in. You don't need new firmware. The import replaces a saved map only if
it's for the same controller.

A map fits one model in one mode. If the controller has a mode switch, set it the
way the map's author did. Another version of the same controller may need its own
map.

### How a map gets built in

We check the map and add it to the next firmware. After that the controller works
without any setup.

Adapt Modern also has a copy of the community
[SDL_GameControllerDB](https://github.com/mdqinc/SDL_GameControllerDB). If you
add your controller's Linux mapping there, it helps every program that uses the
list, and we get it when we update our copy.

## Send a debug file

**Save Device Debug** comes with the first release after v1.1.0. Until then, send
us the controller's USB ID instead. On a Windows PC, plug the controller in and
find it in Device Manager. Open **Properties > Details**, choose **Hardware Ids**
and copy the line with `VID_` and `PID_`.

1. Try both USB ports. If the controller has a mode switch, try each mode.
2. Leave the controller plugged in. In `Adapt.html`, open **Modern2USB** and
   choose **Save Device Debug (.txt)**.
3. [Send us the file](https://github.com/misteraddons/reflex-io/issues/new/choose)
   and say what you tried.

The file lists the USB devices the adapter sees and how far each one got.
Bluetooth and other wireless addresses are left out, because issues are public.

A controller that isn't detected usually needs a fix in our USB code. One fix
often helps many controllers.

## Work on the code

This takes some C++ and USB knowledge. The [README](README.md#building) has the
build steps. USB controllers are read in
[`firmware/input/usb_host/input_usb`](firmware/input/usb_host/input_usb).

We can't merge pull requests here. This repository is generated from our
development one at each release, so a merged change would be overwritten. Open an
issue with a link to your branch instead, and tell us which controllers you tested
it with. If we use it, we'll bring it into the development version.

Maps and code are shared under the firmware's license, GPL-3.0-or-later.
