/* ProcessPeerCerts(), after TLS certificate-list framing, before CA parsing.
 * Some PS3 responses repeat SCEI DNAS Root 05 after the leaf. wolfSSL
 * accepts its zero serial as a locally loaded CA but rejects it as a
 * chain entry. Omit just this exact redundant DER from the work list.
 * The original handshake bytes and totalCerts are not changed. The leaf
 * still needs the local CA, a valid signature, matching name and dates. */
if (args->count == 2 && ssl->options.side == WOLFSSL_CLIENT_END &&
        !ssl->options.verifyNone && ssl->buffers.domainName.buffer != NULL &&
        XSTRCMP((const char*)ssl->buffers.domainName.buffer,
            "a0.ww.np.dl.playstation.net") == 0 &&
        args->certs[1].length == 982u) {
    static const byte root05[32] = {
        0x51,0xd5,0xa7,0x83,0x3f,0x67,0xf1,0xd1,0xc6,0x21,0x2f,0x75,0x99,0x7e,0x4b,0x83,
        0xda,0xda,0x0f,0x79,0x10,0xba,0x4b,0x5a,0x3f,0xa4,0xe9,0xb7,0xb9,0xbc,0x82,0x7c
    };
    byte digest[32];
    if (wc_Sha256Hash(args->certs[1].buffer, args->certs[1].length, digest) == 0 &&
            XMEMCMP(digest, root05, sizeof(root05)) == 0) {
        args->count = 1;
    }
}
