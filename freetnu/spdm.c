/*
 * NVIDIA's confidential computing (data centre GPUs in encrypted virtual
 * machines) wants a cryptographic library for its SPDM sessions. FreeTNU does
 * not offer the feature: every function reports failure, so that a session
 * can never be set up. SPDX-License-Identifier: MIT
 */
_Bool libspdm_aead_aes_gcm_decrypt(void);
_Bool libspdm_aead_aes_gcm_decrypt(void) { return 0; }
_Bool libspdm_aead_aes_gcm_decrypt_prealloc(void);
_Bool libspdm_aead_aes_gcm_decrypt_prealloc(void) { return 0; }
_Bool libspdm_aead_aes_gcm_encrypt(void);
_Bool libspdm_aead_aes_gcm_encrypt(void) { return 0; }
_Bool libspdm_aead_aes_gcm_encrypt_prealloc(void);
_Bool libspdm_aead_aes_gcm_encrypt_prealloc(void) { return 0; }
_Bool libspdm_aead_free(void);
_Bool libspdm_aead_free(void) { return 0; }
_Bool libspdm_aead_gcm_prealloc(void);
_Bool libspdm_aead_gcm_prealloc(void) { return 0; }
_Bool libspdm_asn1_get_tag(void);
_Bool libspdm_asn1_get_tag(void) { return 0; }
_Bool libspdm_check_crypto_backend(void);
_Bool libspdm_check_crypto_backend(void) { return 0; }
_Bool libspdm_decode_base64(void);
_Bool libspdm_decode_base64(void) { return 0; }
_Bool libspdm_ec_compute_key(void);
_Bool libspdm_ec_compute_key(void) { return 0; }
_Bool libspdm_ec_free(void);
_Bool libspdm_ec_free(void) { return 0; }
_Bool libspdm_ec_generate_key(void);
_Bool libspdm_ec_generate_key(void) { return 0; }
_Bool libspdm_ec_get_public_key_from_x509(void);
_Bool libspdm_ec_get_public_key_from_x509(void) { return 0; }
_Bool libspdm_ec_new_by_nid(void);
_Bool libspdm_ec_new_by_nid(void) { return 0; }
_Bool libspdm_ecdsa_sign(void);
_Bool libspdm_ecdsa_sign(void) { return 0; }
_Bool libspdm_ecdsa_verify(void);
_Bool libspdm_ecdsa_verify(void) { return 0; }
_Bool libspdm_encode_base64(void);
_Bool libspdm_encode_base64(void) { return 0; }
_Bool libspdm_hkdf_sha256_expand(void);
_Bool libspdm_hkdf_sha256_expand(void) { return 0; }
_Bool libspdm_hkdf_sha256_extract(void);
_Bool libspdm_hkdf_sha256_extract(void) { return 0; }
_Bool libspdm_hkdf_sha384_expand(void);
_Bool libspdm_hkdf_sha384_expand(void) { return 0; }
_Bool libspdm_hkdf_sha384_extract(void);
_Bool libspdm_hkdf_sha384_extract(void) { return 0; }
_Bool libspdm_hmac_sha256_all(void);
_Bool libspdm_hmac_sha256_all(void) { return 0; }
_Bool libspdm_hmac_sha256_final(void);
_Bool libspdm_hmac_sha256_final(void) { return 0; }
_Bool libspdm_hmac_sha256_free(void);
_Bool libspdm_hmac_sha256_free(void) { return 0; }
_Bool libspdm_hmac_sha256_new(void);
_Bool libspdm_hmac_sha256_new(void) { return 0; }
_Bool libspdm_hmac_sha256_set_key(void);
_Bool libspdm_hmac_sha256_set_key(void) { return 0; }
_Bool libspdm_hmac_sha256_update(void);
_Bool libspdm_hmac_sha256_update(void) { return 0; }
_Bool libspdm_hmac_sha384_all(void);
_Bool libspdm_hmac_sha384_all(void) { return 0; }
_Bool libspdm_random_bytes(void);
_Bool libspdm_random_bytes(void) { return 0; }
_Bool libspdm_rsa_free(void);
_Bool libspdm_rsa_free(void) { return 0; }
_Bool libspdm_rsa_get_public_key_from_x509(void);
_Bool libspdm_rsa_get_public_key_from_x509(void) { return 0; }
_Bool libspdm_rsa_new(void);
_Bool libspdm_rsa_new(void) { return 0; }
_Bool libspdm_rsa_pss_sign(void);
_Bool libspdm_rsa_pss_sign(void) { return 0; }
_Bool libspdm_rsa_pss_verify(void);
_Bool libspdm_rsa_pss_verify(void) { return 0; }
_Bool libspdm_rsa_set_key(void);
_Bool libspdm_rsa_set_key(void) { return 0; }
_Bool libspdm_sha256_duplicate(void);
_Bool libspdm_sha256_duplicate(void) { return 0; }
_Bool libspdm_sha256_final(void);
_Bool libspdm_sha256_final(void) { return 0; }
_Bool libspdm_sha256_free(void);
_Bool libspdm_sha256_free(void) { return 0; }
_Bool libspdm_sha256_hash_all(void);
_Bool libspdm_sha256_hash_all(void) { return 0; }
_Bool libspdm_sha256_init(void);
_Bool libspdm_sha256_init(void) { return 0; }
_Bool libspdm_sha256_new(void);
_Bool libspdm_sha256_new(void) { return 0; }
_Bool libspdm_sha256_update(void);
_Bool libspdm_sha256_update(void) { return 0; }
_Bool libspdm_sha384_duplicate(void);
_Bool libspdm_sha384_duplicate(void) { return 0; }
_Bool libspdm_sha384_final(void);
_Bool libspdm_sha384_final(void) { return 0; }
_Bool libspdm_sha384_free(void);
_Bool libspdm_sha384_free(void) { return 0; }
_Bool libspdm_sha384_hash_all(void);
_Bool libspdm_sha384_hash_all(void) { return 0; }
_Bool libspdm_sha384_init(void);
_Bool libspdm_sha384_init(void) { return 0; }
_Bool libspdm_sha384_new(void);
_Bool libspdm_sha384_new(void) { return 0; }
_Bool libspdm_sha384_update(void);
_Bool libspdm_sha384_update(void) { return 0; }
_Bool libspdm_x509_compare_date_time(void);
_Bool libspdm_x509_compare_date_time(void) { return 0; }
_Bool libspdm_x509_get_cert_from_cert_chain(void);
_Bool libspdm_x509_get_cert_from_cert_chain(void) { return 0; }
_Bool libspdm_x509_get_extended_basic_constraints(void);
_Bool libspdm_x509_get_extended_basic_constraints(void) { return 0; }
_Bool libspdm_x509_get_extended_key_usage(void);
_Bool libspdm_x509_get_extended_key_usage(void) { return 0; }
_Bool libspdm_x509_get_extension_data(void);
_Bool libspdm_x509_get_extension_data(void) { return 0; }
_Bool libspdm_x509_get_issuer_name(void);
_Bool libspdm_x509_get_issuer_name(void) { return 0; }
_Bool libspdm_x509_get_key_usage(void);
_Bool libspdm_x509_get_key_usage(void) { return 0; }
_Bool libspdm_x509_get_serial_number(void);
_Bool libspdm_x509_get_serial_number(void) { return 0; }
_Bool libspdm_x509_get_signature_algorithm(void);
_Bool libspdm_x509_get_signature_algorithm(void) { return 0; }
_Bool libspdm_x509_get_subject_name(void);
_Bool libspdm_x509_get_subject_name(void) { return 0; }
_Bool libspdm_x509_get_validity(void);
_Bool libspdm_x509_get_validity(void) { return 0; }
_Bool libspdm_x509_get_version(void);
_Bool libspdm_x509_get_version(void) { return 0; }
_Bool libspdm_x509_set_date_time(void);
_Bool libspdm_x509_set_date_time(void) { return 0; }
_Bool libspdm_x509_verify_cert(void);
_Bool libspdm_x509_verify_cert(void) { return 0; }
_Bool libspdm_x509_verify_cert_chain(void);
_Bool libspdm_x509_verify_cert_chain(void) { return 0; }
