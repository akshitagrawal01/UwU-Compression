# uwu-codec

Reads and writes `.uwu` images in Python: lossy, lossless, transparency, animation, and packed JPEG files that come back byte for byte.

```python
import numpy as np, uwu_codec
blob = uwu_codec.encode(array, q=12)             # uint8, (H, W, 3) or (H, W, 4); smaller q = better quality
blob = uwu_codec.encode(array, lossless=True)    # exact, also 16-bit
array = uwu_codec.decode(blob)
```

With Pillow:

```python
from PIL import Image
import uwu_codec.pillow_plugin

Image.open("photo.png").save("photo.uwu", lossless=True)
Image.open("photo.uwu").show()
```

For files from unknown sources use `decode(blob, untrusted=True)`, which refuses tiny files that claim to be huge. Pillow does its own size check.

The Windows package needs a 64-bit PC with AVX2 (most PCs since 2013). The Linux package works on every x86-64 PC and is faster with AVX2.
