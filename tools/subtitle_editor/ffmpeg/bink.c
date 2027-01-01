/* FFmpeg's libavcodec/bink.c for the Bink video decoder (watching a cartoon), see config_overrides.h. */
#include "config_overrides.h"
#include "libavcodec/bink.c"

/* ADDED FOR THE EDITOR (2027-01-01): the game's cartoons have ONE key frame, the
 * first, so a jump meant decoding everything before it (seconds). All a Bink
 * decoder carries from frame to frame is the picture before (`last`): handed a
 * kept one, it goes on from there (movie_archive.h MovieVideo). Only for the
 * versions after 'b', which never draw into `last` (the game's are 'i'). */
int mor_bink_go_on_after(AVCodecContext *avctx, const AVFrame *picture);
int mor_bink_go_on_after(AVCodecContext *avctx, const AVFrame *picture)
{
    BinkContext *const c = avctx->priv_data;
    if (c->version <= 'b')
        return -1;
    av_frame_unref(c->last);
    return av_frame_ref(c->last, picture);
}
