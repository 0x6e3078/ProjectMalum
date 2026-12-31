# How the pictures are made

![The same desk three times: the bare 3D models, plain gray clay, and the finished picture](assets/making.webp)

The desk and the cards are 3D scenes, modeled, lit and rendered in [Blender](https://www.blender.org). The macOS screens
are real, recorded on a Raspberry Pi 5.

| Machine | What it does |
| --- | --- |
| **Raspberry Pi 5** | The star. Every macOS screen is recorded on it. |
| Core i7-14700K, 64 GB, two RTX 4070 Ti | Builds the scenes, renders, cuts the film |
| Core i7-13700K, 64 GB, RTX 3080 | Renders, overclocked, fans at 100% |
| Core i7-14700KF, 64 GB, RTX 3080 | Renders, on a short leash because it likes to crash |
| Core i9-11900K, 64 GB, RTX 3070 | Renders |
| MacBook Pro, M1 Pro | Renders the still pictures |

That's five graphics cards. The film's last shot alone is 440 frames. Random frames are rendered a second time on
another machine and compared, so a bad card can't sneak in a wrong pixel.
