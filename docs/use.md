# Use

## Touch

| You do | Windows gets |
| --- | --- |
| tap | a click |
| long press, or tap with two fingers | a right click |
| one finger moves | scrolling, or a title bar that is dragged |
| long press, then move | a drag with the left button |
| two fingers | zoom, moving the picture, and scrolling |
| three fingers, up or down | all windows, or the desktop |
| three fingers, left or right | the next window, or the one before |
| tap with three fingers | Start |
| four fingers, left or right | the window to that side of the screen |
| four fingers, up or down | the window larger or smaller |
| tap with four fingers | the notification area |

Three and four fingers work while the picture is not zoomed, and only where Android does not take them for itself: many phones
make a screenshot with three. Their settings can turn that off.

The **keyboard** appears when you tap where text goes, in Edge too, with a row for Esc, Tab, Ctrl, Alt and other keys above it.

![File Explorer on a Pixel 10 Pro](../site/static/images/explorer.jpg)

## The bar

The handle at the left edge opens it: the keyboard, a window of its own, a shortcut, the phone's storage, installing Windows again,
the log, and help and feedback.

- **Window of its own** turns a program's window into an Android window, with its own card among the recent apps.
- **Add to Home screen** makes an icon that starts the program that way.
- **Phone storage** asks Android for access and gives Windows the phone's files as drive D:. Without it, files can be opened in
  PocketNT from other apps, and handed to them with *Open in Android* and *Share with Android* in Explorer's menu.
- **Install Windows again** gives you a new Windows, in another language if you like. What is on the desktop and in Documents,
  Downloads, Pictures, Music and Videos stays; programs and settings go.
- **Help and feedback** → *Report a problem* shows a report about the phone and the last start of Windows. *Save and open GitHub* puts
  it into a text file in the phone's `Download/PocketNT` folder, together with the whole logs of the last three starts, to attach to an
  issue; *Share* hands the file to another app. Names of your files and web addresses are taken out, and nothing is sent by itself.

## Start and the taskbar

Start searches: type a program's name, in English or in the language of Windows. Its power button shuts Windows down or restarts it.

![The Start menu](../site/static/images/start.jpg)

Windows keeps running when you leave the app. The notification leads back to it, or turns it off.

## A larger screen, a mouse, a keyboard

The desktop takes the size of its window, also on another display. With a keyboard: Alt+Tab, Ctrl+Shift+Esc, and the Windows key with E,
R, D, M, S, N, Tab and the arrows. Android may keep the Windows key for itself.

![The window switcher](../site/static/images/switcher.jpg)

## New versions

Once a day the app asks GitHub whether there is a new PocketNT. GitHub sees that request like a visit to its website; nothing about you or
the phone is added to it. *Help and feedback* → *Check for a new version* turns it off.

## Security

Programs run with the rights of the Android app that hosts them, and nothing more. Inside, PocketNT does not enforce Windows' own
boundaries: file permissions, restricted tokens and app containers are kept but not checked. A browser's sandbox starts, but protects
less than it does on Windows. Do not use PocketNT to open what you do not trust.
