/* The vendored ac3 parser table is not on the decode path: ec3dec feeds whole
 * syncframes, so keep the two symbols it registers without pulling the
 * generic parser framework in. */
#include "parser.h"

int ff_aac_ac3_parse(AVCodecParserContext *s, AVCodecContext *avctx,
		     const uint8_t **poutbuf, int *poutbuf_size,
		     const uint8_t *buf, int buf_size)
{
	(void)s; (void)avctx; (void)poutbuf; (void)poutbuf_size;
	(void)buf; (void)buf_size;
	return -1;
}

void ff_parse_close(AVCodecParserContext *s)
{
	(void)s;
}
