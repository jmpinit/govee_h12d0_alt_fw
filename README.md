https://github.com/user-attachments/assets/9d1acb64-a7d7-483b-b80e-efadb3473290

<img height="600" alt="re_setup" src="https://github.com/user-attachments/assets/b4983994-2e6b-4e79-a0cf-1187b12e4021" />

> ```
> \ O
>  ---
>   | \
>  / \
> ```
>
> Most of this repo is AI-generated except for this section and photos/videos:
>
> A friend gave me one of these lamps. I wanted to have it help wake me up with a fake sunrise but I didn't want to use
> its existing firmware and software so on a lazy Saturday I cracked it open and used AI to reverse engineer it and
> generate this. Here is roughly how the process went:
> 1. Open it up and take a look with my squishy human eyeballs: I saw two DC power supplies and a control board. There is
> a big main aluminum PCB which has the center LEDs and then there are two additional LED rings- one facing forward and
> one facing backward. I saw chips which looked like serial LED drivers. The LED boards each had an obvious power
> connector and then a separate connector that I assumed carried control data. The control PCB had a section that looked
> like it was for switching power to the LEDs. The chip that looked like the main controller didn't have any markings that
> I recognized. On the bottom I saw a WiFi module. Because of how the antennas were connected it seemed like the main
> controller handled Bluetooth and the module just handled WiFi.
> 2. I took a photo of the main SoC and fed that into an agent which was able to figure out what part it was and find an
> SDK which supported it. In the background I let that run to set everything up to the point where we had a minimal PoC
> showing we could compile viable firmware for this chip. This firmware project would serve as the skeleton for what we
> would write later and try to get running on the actual lamp.
> 3. With the light turned on I jammed my oscilloscope into the connectors I thought fed the LED control data. I saw
> serial data at 3.3V. There wasn't a separate clock. And it was the same for the three groups of LEDs. So at this point I
> knew one easy option would be to ditch the existing controller and plug in my own. The LED control data would be easy to
> generate from an Arduino or the like.
> 4. Next I plugged in a logic analyzer and captured a trace showing the LED serial data. I fed that to AI to decode the
> protocol while I continued on.
> 5. I disconnected the main PCB and separated it from the lamp. I took some clear photos of the top and bottom. I fed
> those to an agent and asked it to take notes on what it saw, like silkscreen labels.
> 6. Next I soldered headers onto those debug signals I mentioned above. They were nicely labeled so I knew to expect
> UARTs and SWD. There was a group for the main SoC and a group for the WiFi module.
> 7. I put the PCB back into the lamp and used the headers to plug in my Glasgow Interface Explorer, which is probably my
> favorite embedded hardware tool. It has an FPGA and a microcontroller that provides a USB connection and an excellent
> software stack that allows you to write Python to both define digital logic to run on the FPGA and create the interface
> between it and software running on the host.
> 8. I told an agent about how I connected the Glasgow and essentially asked it to figure out how the lamp worked. I gave
> a little guidance to be passive at first before starting active experiments. I figured it would have done that anyway
> but it made me feel a little less worried that it would brick the lamp right out of the gate. It looked at the UART
> during startup which turned out to be very fruitful because the lamp's firmware dumps a bunch of useful details there
> when the lamp starts up. It continued on. This step went on for several hours while I went off and did other things. It
> would occasionally ping me to power cycle the lamp. And sometimes I checked in because I was curious what it was up to
> or if it was stuck on something dumb. Eventually though it had explored the system and knew enough for us to try running
> custom firmware.
> 9. Running custom firmware went smoothly. First in RAM to minimize the risk of bricking the lamp. By running its own
> code on the lamp it figured out how to control the LEDs, then Bluetooth, then WiFi. For the LEDs I pointed a webcam at
> the lamp guts splayed out on the floor with paper behind it so the light from the back ring of LEDs was visible. The
> agents then used the webcam to map where the LEDs were and validate the color channel mapping. For Bluetooth it could
> just use my laptop's Bluetooth support for testing. But for WiFi I plugged in an ESP32 dev board so it could write
> firmware for that to host an AP for the lamp to connect to.
> 10. At this point custom firmware was controlling all the hardware features of the lamp so I turned my attention to what
> I actually wanted it to do for real in my home. I wanted to set and forget it and have it wake me with a fake sunrise,
> but I wanted to leave open the possibility for tweaking it and playing with doing other things on it without opening it
> up. So I decided I'd have it run Lua code to control the lighting. I wanted to lock it down so it couldn't be used as a
> hacker's foothold in my home so a relatively significant amount of attention was paid to restricting how authentication
> works and gets bootstrapped and limiting what the Lua code can do and generally limiting things so it can't do what I
> wouldn't want it to do but can do things I don't know I want it to do but will later (without me needing to open it up).
> 11. I set it up near my bed and it has been running for a while and I'm happy with it. The fake sunrise works really
> well for me personally- it wakes me up gently and reliably as opposed to the shock of an audible alarm. In terms of
> workload it took varying amounts of attention for a whole Saturday but has pretty much just worked since that day.
>
> I'm sharing this repo just in case it's useful to someone else.

# Alternative firmware for the Govee H12D0 Sky Ceiling Light

This project runs programmable Lua lighting on the H12D0. It includes a
location-based sunrise, local control over Wi-Fi and Bluetooth LE, and a web
app for manual lighting, scenes, and sunrise demos.

- **`lamp`** runs the lighting engine, Lua, Bluetooth, and settings on the FR3091E-C.
- **`netcop`** provides Wi-Fi and time synchronization on the RTL8720CF.

Start with the [build and installation guide](docs/install.md), then
[provision the light over Bluetooth](docs/provisioning.md) and
[run the home app](docs/home-app.md).

## Try it on a computer

Install a host C compiler, GNU Make, Python 3.11 or newer, and Lua 5.4.
From the repository root:

```sh
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r requirements.txt
make setup
make test
make lua
make sim
```

The simulator prints an approximation of the light output in the terminal.
Use `tools/h12d0 --sim` to address it from another terminal. The application
integration tests provision their own simulated lights.

## Documentation

- [H12D0 hardware reference](docs/hardware/README.md)
- [Firmware architecture and protocol](docs/lamp-firmware.md)
- [Lua API](docs/lua-api.md) and [writing and uploading programs](docs/lua-programs.md)
- [LED zone map](docs/led-map.md)
- [Project license](LICENSE) and [third-party components](THIRD_PARTY.md)
