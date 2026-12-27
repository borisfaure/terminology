#ifndef TERMINOLOGY_TERMSRV_TYPES_H_
#define TERMINOLOGY_TERMSRV_TYPES_H_ 1

typedef enum
{
   /* become the only client sending input, pausing the previous one */
   TSRV_ATTACH_HIJACK   = 0,
   /* send input alongside the other clients */
   TSRV_ATTACH_SHARED   = 1,
   /* only watch, input is dropped */
   TSRV_ATTACH_READONLY = 2
} TermSrvAttachMode;

#endif
