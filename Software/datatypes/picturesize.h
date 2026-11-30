/*
 * The default largest picture size (the environment variable
 * A314/PictureSize), shared by a314picture.datatype and
 * Prefs/A314/Pictures so that both use the same one.
 *
 * With picture.datatype V43 or later (Workbench 3.5, 3.9, 3.2) a picture is
 * kept as 24-bit pixels in any memory; with an older one (3.0, 3.1) as a
 * bitmap of 8 planes in chip memory, so the default is smaller there.
 */

#ifndef PICTURESIZE_H
#define PICTURESIZE_H

#define PICTURE_V43	43	/* the picture.datatype version that takes 24-bit pixels */

#define DEFAULT_W	1280
#define DEFAULT_H	1024
#define DEFAULT_W_V40	640
#define DEFAULT_H_V40	512

#endif
