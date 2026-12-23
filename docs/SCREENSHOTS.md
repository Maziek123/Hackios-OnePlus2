# Screenshots

iOS 15.6 on the OnePlus 2. Back to the [README](../README.md).

## 14 December 2026

Taken by the kernel and sent to the Mac over USB (`tools/op2remote.py`, command `shot`), at half the screen's size. The GPU
drew all of them. At the time the clock started at 04:01 on Friday 13 November, because the kernel did not yet read the phone's
clock chip (since 17 December 2026, `bsd/dev/op2_clock.c` keeps the time across reboots once it has been set).

| Lock screen | Home screen | App Library |
|:---:|:---:|:---:|
| <img src="img-ios15-lock.jpg" width="240" alt="iOS 15 lock screen on the OnePlus 2"> | <img src="img-ios15-home.jpg" width="240" alt="iOS 15 home screen on the OnePlus 2, with two widgets"> | <img src="img-ios15-applibrary.jpg" width="240" alt="iOS 15 App Library on the OnePlus 2"> |
| About 90 seconds after the start. The wallpaper is one of iOS 15's own. | The Calendar widget draws. The Maps widget shows only its background colour. "Searching": the mobile network does not work. | Sorted into groups by iOS. Updated 17 December: the background is now the blurred wallpaper (it was black, with a reddish strip at the bottom). |

| Settings | Choosing a wallpaper | Flappy Bird |
|:---:|:---:|:---:|
| <img src="img-ios15-settings.jpg" width="240" alt="The Settings app of iOS 15 on the OnePlus 2"> | <img src="img-ios15-wallpapers.jpg" width="240" alt="The wallpaper picker of iOS 15 on the OnePlus 2"> | <img src="img-ios15-flappybird.jpg" width="240" alt="Flappy Bird on the OnePlus 2 after a round with 29 points"> |
| The list scrolls by touch, or from the Mac over USB. | Settings > Wallpaper > Choose > Stills, light and dark versions. HEIC files, decoded by our own decoder (`userland/op2video`). | A SpriteKit game after a round with 29 points and a gold medal. The game's own counter at the bottom right shows 53.5 fps. |

## The first boots, 5 December 2026

Photos of the phone's screen.

| Progress bar | Apple logo | Hello |
|:---:|:---:|:---:|
| <img src="img-ios15-boot.jpg" width="240" alt="OnePlus 2 booting iOS 15: Apple logo and progress bar"> | <img src="img-ios15-apple-logo.jpg" width="240" alt="OnePlus 2 booting iOS 15: Apple logo"> | <img src="img-ios15-hello.jpg" width="240" alt="The welcome screen of iOS 15 on the OnePlus 2"> |
| The kernel's boot screen while launchd starts iOS 15. | Still booting, after the progress bar. | The welcome screen of iOS 15's setup. |
