/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "tls.h"

#include <arpa/inet.h>
#include <errno.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <string.h>
#include <sys/stat.h>

/* Description of the most specific error that OpenSSL has recorded. */
static const char *reason(void)
{
	unsigned long code = ERR_peek_last_error();
	const char *text = code ? ERR_reason_error_string(code) : NULL;

	if (code && ERR_SYSTEM_ERROR(code))
		text = strerror(ERR_GET_REASON(code));
	return text ? text : "unknown error";
}

int tls_fail(struct error *e, const char *what, SSL *ssl, int result)
{
	int saved = errno;
	long verified = SSL_get_verify_result(ssl);

	switch (SSL_get_error(ssl, result)) {
	case SSL_ERROR_ZERO_RETURN:
		return fail(e, "%s: the server closed the connection", what);
	case SSL_ERROR_WANT_READ:	/* the time limit of the socket */
	case SSL_ERROR_WANT_WRITE:
		return fail(e, "%s: the server does not answer", what);
	case SSL_ERROR_SYSCALL:
		return fail(e, "%s: %s", what,
			    saved ? strerror(saved)
				  : "the server closed the connection");
	default:
		if (verified != X509_V_OK)
			return fail(e, "%s: the server's certificate is not accepted: %s",
				    what, X509_verify_cert_error_string(verified));
		return fail(e, "%s: %s", what, reason());
	}
}

/* Nobody may be there to type a passphrase, such as when a system boots. */
static int no_passphrase(char *buffer, int size, int writing, void *context)
{
	(void)buffer;
	(void)size;
	(void)writing;
	(void)context;
	return -1;
}

static int use_identity(SSL *ssl, const struct tls_settings *settings,
			struct error *e)
{
	struct stat status;

	if (stat(settings->key, &status) != 0)
		return fail(e, "cannot use key '%s': %s",
			    settings->key, strerror(errno));
	if (status.st_mode & S_IRWXO)
		return fail(e, "key '%s' is accessible to everybody: "
			    "use chmod to protect it", settings->key);

	ERR_clear_error();
	if (SSL_use_certificate_chain_file(ssl, settings->certificate) != 1)
		return fail(e, "cannot use certificate '%s': %s",
			    settings->certificate, reason());
	if (SSL_use_PrivateKey_file(ssl, settings->key, SSL_FILETYPE_PEM) != 1)
		return fail(e, "cannot use key '%s': %s. "
			    "It has to be a PEM file without a passphrase",
			    settings->key, reason());
	return 0;	/* that both belong together is checked by the latter */
}

static int expect_server(SSL *ssl, const char *name, struct error *e)
{
	X509_VERIFY_PARAM *rules = SSL_get0_param(ssl);
	unsigned char address[sizeof(struct in6_addr)];
	int is_address = inet_pton(AF_INET, name, address) == 1 ||
			 inet_pton(AF_INET6, name, address) == 1;

	X509_VERIFY_PARAM_set_hostflags(rules,
					X509_CHECK_FLAG_NEVER_CHECK_SUBJECT |
					X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
	if (is_address ? X509_VERIFY_PARAM_set1_ip_asc(rules, name) != 1
		       : X509_VERIFY_PARAM_set1_host(rules, name, 0) != 1 ||
			 SSL_set_tlsext_host_name(ssl, name) != 1)
		return fail(e, "invalid server name '%s'", name);
	return 0;
}

static SSL_CTX *new_context(const struct tls_settings *settings,
			    struct error *e)
{
	SSL_CTX *context = SSL_CTX_new(TLS_client_method());

	if (!context) {
		fail(e, "TLS: %s", reason());
		return NULL;
	}
	SSL_CTX_set_min_proto_version(context, TLS1_3_VERSION);
	SSL_CTX_set_verify(context, SSL_VERIFY_PEER, NULL);
	SSL_CTX_set_session_cache_mode(context, SSL_SESS_CACHE_OFF);
	SSL_CTX_set_default_passwd_cb(context, no_passphrase);
	SSL_CTX_set_mode(context, SSL_MODE_ENABLE_PARTIAL_WRITE |
				  SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

	/*
	 * The kernel can not renew keys, and an AES-GCM key is worn out after
	 * some 390 GB.  ChaCha20 has no limit that a mount can reach.
	 */
	if (settings->in_kernel &&
	    (!(SSL_CTX_set_options(context, SSL_OP_ENABLE_KTLS) &
	       SSL_OP_ENABLE_KTLS) ||
	     SSL_CTX_set_ciphersuites(context,
				      "TLS_CHACHA20_POLY1305_SHA256") != 1)) {
		fail(e, "TLS: %s", reason());
		SSL_CTX_free(context);
		return NULL;
	}

	if (settings->authorities
	    ? SSL_CTX_load_verify_file(context, settings->authorities) != 1
	    : SSL_CTX_set_default_verify_paths(context) != 1) {
		fail(e, "cannot use authorities '%s': %s",
		     settings->authorities ? settings->authorities : "system",
		     reason());
		SSL_CTX_free(context);
		return NULL;
	}
	return context;
}

SSL *tls_connect(int fd, const struct tls_settings *settings, struct error *e)
{
	SSL_CTX *context;
	SSL *ssl;
	int result;

	ERR_clear_error();
	context = new_context(settings, e);
	if (!context)
		return NULL;
	ssl = SSL_new(context);
	SSL_CTX_free(context);	/* the connection keeps it */
	if (!ssl || SSL_set_fd(ssl, fd) != 1) {
		fail(e, "TLS: %s", reason());
		SSL_free(ssl);
		return NULL;
	}

	if (use_identity(ssl, settings, e) != 0 ||
	    expect_server(ssl, settings->server_name, e) != 0) {
		SSL_free(ssl);
		return NULL;
	}

	ERR_clear_error();
	errno = 0;
	result = SSL_connect(ssl);
	if (result != 1) {
		tls_fail(e, "TLS handshake", ssl, result);
		SSL_free(ssl);
		return NULL;
	}
	SSL_certs_clear(ssl);	/* the private key is not needed any more */

	if (settings->in_kernel &&
	    !(BIO_get_ktls_send(SSL_get_wbio(ssl)) &&
	      BIO_get_ktls_recv(SSL_get_rbio(ssl)))) {
		fail(e, "the kernel or OpenSSL can not do TLS by itself: it needs "
			"'modprobe tls', OpenSSL 3.2 and ChaCha20. "
			"Leave out the option ktls");
		SSL_free(ssl);
		return NULL;
	}
	return ssl;
}

int tls_user_of(const char *certificate, char *user, size_t size,
		struct error *e)
{
	GENERAL_NAMES *names = NULL;
	X509 *x509 = NULL;
	BIO *file;
	int i, found = 0, result = 0;

	ERR_clear_error();
	file = BIO_new_file(certificate, "r");
	if (file)
		x509 = PEM_read_bio_X509(file, NULL, no_passphrase, NULL);
	BIO_free(file);
	if (!x509)
		return fail(e, "cannot use certificate '%s': %s",
			    certificate, reason());

	names = X509_get_ext_d2i(x509, NID_subject_alt_name, NULL, NULL);
	for (i = 0; names && i < sk_GENERAL_NAME_num(names); i++) {
		const GENERAL_NAME *name = sk_GENERAL_NAME_value(names, i);
		const char *text;
		size_t length, local;

		if (name->type != GEN_EMAIL)
			continue;
		found++;
		text = (const char *)ASN1_STRING_get0_data(name->d.rfc822Name);
		length = (size_t)ASN1_STRING_length(name->d.rfc822Name);
		local = strcspn(text, "@");
		if (memchr(text, '\0', length) || text[local] != '@' ||
		    local == 0 || local >= size) {
			found = 0;
			break;
		}
		memcpy(user, text, local);
		user[local] = '\0';
	}
	GENERAL_NAMES_free(names);
	X509_free(x509);

	if (found != 1)
		result = fail(e, "certificate '%s' does not name one user by an "
			      "email address: use the option uname=", certificate);
	return result;
}
