/* tx.c still lists the double table so its generic dispatch compiles; keep
 * it empty rather than pulling the unused double transform family in. */
#include "tx_priv.h"

const FFTXCodelet * const ff_tx_codelet_list_double_c[] = { NULL };
