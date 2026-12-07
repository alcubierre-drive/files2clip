# files2clip
small daemon that claims an empty directory (fuse3) and consumes all files in it
to the wayland clipboard. It's a clipboard black hole.

    files2clip [-t SECONDS] MOUNTPOINT

`-t` drops a paste whose reader takes no data for SECONDS (default 10, `0`
waits forever), so a hung client can't pin a writer thread.
