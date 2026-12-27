/*
 * New cryptographic library (ncrypt.dll)
 *
 * Copyright 2016 Alex Henrie
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>
#include <stdlib.h>

#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "winreg.h"
#include "ncrypt.h"
#include "bcrypt.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(ncrypt);

#ifndef NCRYPT_MACHINE_KEY_FLAG
#define NCRYPT_MACHINE_KEY_FLAG   0x00000020
#endif
#ifndef NCRYPT_OVERWRITE_KEY_FLAG
#define NCRYPT_OVERWRITE_KEY_FLAG 0x00000080
#endif

enum algid
{
    /* symmetric */
    AES,
    /* asymmetric */
    RSA,
    DSA,
    ECDSA,
    ECDSA_P256,
    ECDSA_P384,
    ECDSA_P521,
};

enum object_type
{
    KEY,
    PROVIDER,
};

struct object_property
{
    WCHAR *key;
    DWORD  value_size;
    void  *value;
};

struct object
{
    enum object_type        type;
    LONG                    refs;
    DWORD                   num_properties;
    struct object_property *properties;
};

struct key
{
    struct object     obj;
    enum algid        algid;
    BCRYPT_KEY_HANDLE handle;
    WCHAR            *name;    /* persisted key name, NULL for an ephemeral key */
    DWORD             flags;   /* NCRYPT_MACHINE_KEY_FLAG of a persisted key */
    DWORD             keyspec;
};

struct provider
{
    struct object obj;
};

static SECURITY_STATUS map_ntstatus(NTSTATUS status)
{
    switch (status)
    {
    case STATUS_INVALID_HANDLE:    return NTE_INVALID_HANDLE;
    case STATUS_INVALID_SIGNATURE: return NTE_BAD_SIGNATURE;
    case STATUS_SUCCESS:           return ERROR_SUCCESS;
    case STATUS_INVALID_PARAMETER: return NTE_INVALID_PARAMETER;
    case STATUS_NO_MEMORY:         return NTE_NO_MEMORY;
    case STATUS_NOT_SUPPORTED:     return NTE_NOT_SUPPORTED;
    case NTE_BAD_DATA:             return NTE_BAD_DATA;
    case STATUS_BUFFER_TOO_SMALL:  return NTE_BUFFER_TOO_SMALL;
    default:
        FIXME("unhandled status %#lx\n", status);
        return NTE_INTERNAL_ERROR;
    }
}

static struct key *allocate_key(void)
{
    struct key *ret;
    if (!(ret = calloc(1, sizeof(*ret)))) return NULL;
    ret->obj.type = KEY;
    ret->obj.refs = 1;
    return ret;
}

static struct provider *allocate_provider(void)
{
    struct provider *ret;
    if (!(ret = calloc(1, sizeof(*ret)))) return NULL;
    ret->obj.type = PROVIDER;
    ret->obj.refs = 1;
    return ret;
}

static void provider_addref(NCRYPT_PROV_HANDLE handle)
{
    struct provider *provider = (struct provider *)handle;
    InterlockedIncrement(&provider->obj.refs);
}

static struct object_property *get_object_property(struct object *object, const WCHAR *name)
{
    unsigned int i;
    for (i = 0; i < object->num_properties; i++)
    {
        struct object_property *property = &object->properties[i];
        if (!lstrcmpW(property->key, name)) return property;
    }
    return NULL;
}

struct object_property *add_object_property(struct object *object, const WCHAR *name)
{
    struct object_property *property;

    if (!object->num_properties)
    {
        if (!(object->properties = malloc(sizeof(*property))))
        {
            ERR("Error allocating memory.\n");
            return NULL;
        }
        property = &object->properties[object->num_properties++];
    }
    else
    {
        struct object_property *tmp;
        if (!(tmp = realloc(object->properties, sizeof(*property) * (object->num_properties + 1))))
        {
            ERR("Error allocating memory.\n");
            return NULL;
        }
        object->properties = tmp;
        property = &object->properties[object->num_properties++];
    }

    memset(property, 0, sizeof(*property));
    if (!(property->key = wcsdup(name)))
    {
        ERR("Error allocating memory.\n");
        return NULL;
    }

    return property;
}

static SECURITY_STATUS set_object_property(struct object *object, const WCHAR *name, BYTE *value, DWORD value_size)
{
    struct object_property *property = get_object_property(object, name);
    void *tmp;

    if (!property && !(property = add_object_property(object, name))) return NTE_NO_MEMORY;

    property->value_size = value_size;
    if (!(tmp = realloc(property->value, value_size)))
    {
        ERR("Error allocating memory.\n");
        free(property->key);
        property->key = NULL;
        return NTE_NO_MEMORY;
    }

    property->value = tmp;
    memcpy(property->value, value, value_size);

    return ERROR_SUCCESS;
}

static struct key *create_key_object(enum algid algid, NCRYPT_PROV_HANDLE provider)
{
    NCRYPT_SUPPORTED_LENGTHS supported_lengths = {512, 16384, 8, 1024};
    struct key *key;
    DWORD dw_value;

    if (!(key = allocate_key())) return NULL;

    switch (algid)
    {
    case RSA:
        key->algid = RSA;
        set_object_property(&key->obj, NCRYPT_ALGORITHM_PROPERTY, (BYTE *)BCRYPT_RSA_ALGORITHM,
                            sizeof(BCRYPT_RSA_ALGORITHM));
        set_object_property(&key->obj, NCRYPT_ALGORITHM_GROUP_PROPERTY, (BYTE *)BCRYPT_RSA_ALGORITHM,
                            sizeof(BCRYPT_RSA_ALGORITHM));
        set_object_property(&key->obj, NCRYPT_LENGTHS_PROPERTY, (BYTE *)&supported_lengths,
                            sizeof(supported_lengths));
        dw_value = 128;
        set_object_property(&key->obj, NCRYPT_BLOCK_LENGTH_PROPERTY, (BYTE *)&dw_value, sizeof(dw_value));
        dw_value = 128;
        set_object_property(&key->obj, BCRYPT_SIGNATURE_LENGTH, (BYTE *)&dw_value, sizeof(dw_value));
        break;

    case ECDSA_P256:
        key->algid = ECDSA_P256;
        set_object_property(&key->obj, NCRYPT_ALGORITHM_PROPERTY, (BYTE *)BCRYPT_ECDSA_P256_ALGORITHM,
                            sizeof(BCRYPT_ECDSA_P256_ALGORITHM));
        set_object_property(&key->obj, NCRYPT_ALGORITHM_GROUP_PROPERTY, (BYTE *)BCRYPT_ECDSA_ALGORITHM,
                            sizeof(BCRYPT_ECDSA_ALGORITHM));
        break;

    case ECDSA_P384:
        key->algid = ECDSA_P384;
        set_object_property(&key->obj, NCRYPT_ALGORITHM_PROPERTY, (BYTE *)BCRYPT_ECDSA_P384_ALGORITHM,
                            sizeof(BCRYPT_ECDSA_P384_ALGORITHM));
        set_object_property(&key->obj, NCRYPT_ALGORITHM_GROUP_PROPERTY, (BYTE *)BCRYPT_ECDSA_ALGORITHM,
                            sizeof(BCRYPT_ECDSA_ALGORITHM));
        break;

    case ECDSA_P521:
        key->algid = ECDSA_P521;
        set_object_property(&key->obj, NCRYPT_ALGORITHM_PROPERTY, (BYTE *)BCRYPT_ECDSA_P521_ALGORITHM,
                            sizeof(BCRYPT_ECDSA_P521_ALGORITHM));
        set_object_property(&key->obj, NCRYPT_ALGORITHM_GROUP_PROPERTY, (BYTE *)BCRYPT_ECDSA_ALGORITHM,
                            sizeof(BCRYPT_ECDSA_ALGORITHM));
        break;

    default:
        ERR("Invalid algid %#x\n", algid);
        return NULL;
    }

    dw_value = 0;
    set_object_property(&key->obj, NCRYPT_EXPORT_POLICY_PROPERTY, (BYTE *)&dw_value, sizeof(dw_value));
    dw_value = NCRYPT_ALLOW_ALL_USAGES;
    set_object_property(&key->obj, NCRYPT_KEY_USAGE_PROPERTY, (BYTE *)&dw_value, sizeof(dw_value));
    dw_value = 0;
    set_object_property(&key->obj, NCRYPT_KEY_TYPE_PROPERTY, (BYTE *)&dw_value, sizeof(dw_value));
    provider_addref(provider);
    set_object_property(&key->obj, NCRYPT_PROVIDER_HANDLE_PROPERTY, (BYTE *)&provider, sizeof(provider));
    return key;
}

/* Persisted keys of the software key storage provider. Windows keeps them in DPAPI-protected files;
 * here the private key blob is kept in the prefix's registry, HKCU (HKLM for NCRYPT_MACHINE_KEY_FLAG)
 * Software\Wine\NCrypt\UserKeys (MachineKeys) \ <name>, so a key created by NCryptCreatePersistedKey +
 * NCryptFinalizeKey can be opened again by NCryptOpenKey, also by later processes (the Epic Online
 * Services SDK keeps its DPoP signing key "Epic/EpicGamesLauncher/EOS/Auth" this way). */
static const WCHAR user_keys_path[]    = L"Software\\Wine\\NCrypt\\UserKeys";
static const WCHAR machine_keys_path[] = L"Software\\Wine\\NCrypt\\MachineKeys";

static void append_hex(WCHAR *p, unsigned int v)
{
    int i;
    for (i = 7; i >= 0; i--)
    {
        unsigned int d = (v >> (i * 4)) & 0xf;
        *p++ = d < 10 ? '0' + d : 'a' + d - 10;
    }
}

/* Registry key name for a key name: backslashes would make subkeys, and key names are limited to
 * 255 characters, so very long names are replaced by a hash. */
static WCHAR *store_key_name(const WCHAR *name)
{
    WCHAR *ret, *p;

    if (wcslen(name) > 200)
    {
        unsigned int h1 = 2166136261u, h2 = 5381;
        const WCHAR *q;

        for (q = name; *q; q++)
        {
            WCHAR c = (*q >= 'A' && *q <= 'Z') ? *q + 32 : *q;
            h1 = (h1 ^ c) * 16777619u;
            h2 = h2 * 33 + c;
        }
        if (!(ret = malloc(18 * sizeof(WCHAR)))) return NULL;
        ret[0] = '#';
        append_hex(ret + 1, h1);
        append_hex(ret + 9, h2);
        ret[17] = 0;
        return ret;
    }
    if (!(ret = wcsdup(name))) return NULL;
    for (p = ret; *p; p++) if (*p == '\\') *p = '/';
    return ret;
}

static LSTATUS open_key_store(DWORD flags, BOOL create, HKEY *ret)
{
    HKEY root = (flags & NCRYPT_MACHINE_KEY_FLAG) ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    const WCHAR *path = (flags & NCRYPT_MACHINE_KEY_FLAG) ? machine_keys_path : user_keys_path;

    if (create) return RegCreateKeyExW(root, path, 0, NULL, 0, KEY_ALL_ACCESS, NULL, ret, NULL);
    return RegOpenKeyExW(root, path, 0, KEY_ALL_ACCESS, ret);
}

static BOOL stored_key_exists(const WCHAR *name, DWORD flags)
{
    WCHAR *store_name;
    HKEY store, hkey;
    BOOL ret = FALSE;

    if (!(store_name = store_key_name(name))) return FALSE;
    if (!open_key_store(flags, FALSE, &store))
    {
        if (!RegOpenKeyExW(store, store_name, 0, KEY_READ, &hkey))
        {
            ret = TRUE;
            RegCloseKey(hkey);
        }
        RegCloseKey(store);
    }
    free(store_name);
    return ret;
}

static void delete_stored_key(const WCHAR *name, DWORD flags)
{
    WCHAR *store_name;
    HKEY store;

    if (!(store_name = store_key_name(name))) return;
    if (!open_key_store(flags, FALSE, &store))
    {
        RegDeleteKeyW(store, store_name);
        RegCloseKey(store);
    }
    free(store_name);
}

static const WCHAR *algid_name(enum algid algid)
{
    switch (algid)
    {
    case RSA:        return BCRYPT_RSA_ALGORITHM;
    case ECDSA_P256: return BCRYPT_ECDSA_P256_ALGORITHM;
    case ECDSA_P384: return BCRYPT_ECDSA_P384_ALGORITHM;
    case ECDSA_P521: return BCRYPT_ECDSA_P521_ALGORITHM;
    default:         return NULL;
    }
}

static const WCHAR *private_blob_type(enum algid algid)
{
    return algid == RSA ? BCRYPT_RSAFULLPRIVATE_BLOB : BCRYPT_ECCPRIVATE_BLOB;
}

static SECURITY_STATUS set_key_name(struct key *key, const WCHAR *name, DWORD flags, DWORD keyspec)
{
    if (!(key->name = wcsdup(name))) return NTE_NO_MEMORY;
    key->flags = flags & NCRYPT_MACHINE_KEY_FLAG;
    key->keyspec = keyspec;
    set_object_property(&key->obj, NCRYPT_NAME_PROPERTY, (BYTE *)name, (wcslen(name) + 1) * sizeof(WCHAR));
    return ERROR_SUCCESS;
}

static BOOL reg_set_string(HKEY hkey, const WCHAR *value, const WCHAR *str)
{
    return !RegSetValueExW(hkey, value, 0, REG_SZ, (const BYTE *)str, (wcslen(str) + 1) * sizeof(WCHAR));
}

static WCHAR *reg_get_string(HKEY hkey, const WCHAR *value)
{
    DWORD type, size = 0;
    WCHAR *ret;

    if (RegQueryValueExW(hkey, value, NULL, &type, NULL, &size) || type != REG_SZ || !size) return NULL;
    if (!(ret = calloc(1, size + sizeof(WCHAR)))) return NULL;
    if (RegQueryValueExW(hkey, value, NULL, &type, (BYTE *)ret, &size))
    {
        free(ret);
        return NULL;
    }
    return ret;
}

static SECURITY_STATUS store_key(struct key *key)
{
    const WCHAR *alg = algid_name(key->algid), *type = private_blob_type(key->algid);
    SECURITY_STATUS ret = NTE_INTERNAL_ERROR;
    WCHAR *store_name = NULL;
    HKEY store = NULL, hkey = NULL;
    UCHAR *blob = NULL;
    ULONG size = 0;
    NTSTATUS status;

    if (!alg) return NTE_NOT_SUPPORTED;
    if ((status = BCryptExportKey(key->handle, NULL, type, NULL, 0, &size, 0))) return map_ntstatus(status);
    if (!(blob = malloc(size))) return NTE_NO_MEMORY;
    if ((status = BCryptExportKey(key->handle, NULL, type, blob, size, &size, 0)))
    {
        ret = map_ntstatus(status);
        goto done;
    }
    if (!(store_name = store_key_name(key->name)))
    {
        ret = NTE_NO_MEMORY;
        goto done;
    }
    if (open_key_store(key->flags, TRUE, &store)) goto done;
    if (RegCreateKeyExW(store, store_name, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &hkey, NULL)) goto done;
    if (!reg_set_string(hkey, L"Name", key->name) || !reg_set_string(hkey, L"Algorithm", alg)
        || !reg_set_string(hkey, L"BlobType", type)
        || RegSetValueExW(hkey, L"KeySpec", 0, REG_DWORD, (BYTE *)&key->keyspec, sizeof(key->keyspec))
        || RegSetValueExW(hkey, L"Blob", 0, REG_BINARY, blob, size))
        goto done;
    ret = ERROR_SUCCESS;

done:
    if (hkey) RegCloseKey(hkey);
    if (store) RegCloseKey(store);
    if (blob)
    {
        SecureZeroMemory(blob, size);
        free(blob);
    }
    free(store_name);
    return ret;
}

static SECURITY_STATUS load_key(NCRYPT_PROV_HANDLE provider, const WCHAR *name, DWORD keyspec, DWORD flags,
                                struct key **ret_key)
{
    SECURITY_STATUS ret = NTE_BAD_KEYSET;
    WCHAR *store_name, *alg = NULL, *type = NULL;
    HKEY store = NULL, hkey = NULL;
    BCRYPT_ALG_HANDLE alg_handle;
    DWORD size = 0, regtype;
    struct key *key = NULL;
    enum algid algid;
    BYTE *blob = NULL;
    NTSTATUS status;
    ULONG bitlen;

    if (!(store_name = store_key_name(name))) return NTE_NO_MEMORY;
    if (open_key_store(flags, FALSE, &store) || RegOpenKeyExW(store, store_name, 0, KEY_READ, &hkey)) goto done;

    ret = NTE_BAD_DATA;
    if (!(alg = reg_get_string(hkey, L"Algorithm")) || !(type = reg_get_string(hkey, L"BlobType"))) goto done;
    if (RegQueryValueExW(hkey, L"Blob", NULL, &regtype, NULL, &size) || regtype != REG_BINARY || !size) goto done;
    if (!(blob = malloc(size)))
    {
        ret = NTE_NO_MEMORY;
        goto done;
    }
    if (RegQueryValueExW(hkey, L"Blob", NULL, &regtype, blob, &size)) goto done;

    if (!wcsicmp(alg, BCRYPT_RSA_ALGORITHM))
    {
        if (size < sizeof(BCRYPT_RSAKEY_BLOB)) goto done;
        algid = RSA;
        alg_handle = BCRYPT_RSA_ALG_HANDLE;
        bitlen = ((BCRYPT_RSAKEY_BLOB *)blob)->BitLength;
    }
    else if (!wcsicmp(alg, BCRYPT_ECDSA_P256_ALGORITHM))
    {
        algid = ECDSA_P256;
        alg_handle = BCRYPT_ECDSA_P256_ALG_HANDLE;
        bitlen = 256;
    }
    else if (!wcsicmp(alg, BCRYPT_ECDSA_P384_ALGORITHM))
    {
        algid = ECDSA_P384;
        alg_handle = BCRYPT_ECDSA_P384_ALG_HANDLE;
        bitlen = 384;
    }
    else if (!wcsicmp(alg, BCRYPT_ECDSA_P521_ALGORITHM))
    {
        algid = ECDSA_P521;
        alg_handle = BCRYPT_ECDSA_P521_ALG_HANDLE;
        bitlen = 521;
    }
    else
    {
        FIXME("stored key %s: algorithm %s not handled\n", wine_dbgstr_w(name), wine_dbgstr_w(alg));
        goto done;
    }

    if (!(key = create_key_object(algid, provider)))
    {
        ret = NTE_NO_MEMORY;
        goto done;
    }
    if ((status = BCryptImportKeyPair(alg_handle, NULL, type, &key->handle, blob, size, 0)))
    {
        ret = map_ntstatus(status);
        goto done;
    }
    set_object_property(&key->obj, NCRYPT_LENGTH_PROPERTY, (BYTE *)&bitlen, sizeof(bitlen));
    set_object_property(&key->obj, BCRYPT_PUBLIC_KEY_LENGTH, (BYTE *)&bitlen, sizeof(bitlen));
    if ((ret = set_key_name(key, name, flags, keyspec))) goto done;

    *ret_key = key;
    key = NULL;
    ret = ERROR_SUCCESS;

done:
    if (key) NCryptFreeObject((NCRYPT_HANDLE)key);
    if (hkey) RegCloseKey(hkey);
    if (store) RegCloseKey(store);
    if (blob)
    {
        SecureZeroMemory(blob, size);
        free(blob);
    }
    free(alg);
    free(type);
    free(store_name);
    return ret;
}

SECURITY_STATUS WINAPI NCryptCreatePersistedKey(NCRYPT_PROV_HANDLE provider, NCRYPT_KEY_HANDLE *handle,
                                                const WCHAR *algid, const WCHAR *name, DWORD keyspec, DWORD flags)
{
    struct key *key;
    DWORD bitlen;
    NTSTATUS status;
    SECURITY_STATUS ret;
    BCRYPT_ALG_HANDLE alg;

    TRACE("(%#Ix, %p, %s, %s, %#lx, %#lx)\n", provider, handle, wine_dbgstr_w(algid), wine_dbgstr_w(name),
          keyspec, flags);

    if (!provider) return NTE_INVALID_HANDLE;
    if (!algid) return HRESULT_FROM_WIN32(RPC_X_NULL_REF_POINTER);
    if (name && !(flags & NCRYPT_OVERWRITE_KEY_FLAG) && stored_key_exists(name, flags)) return NTE_EXISTS;

    if (!wcsicmp(algid, BCRYPT_RSA_ALGORITHM))
    {
        if (!(key = create_key_object(RSA, provider))) return NTE_NO_MEMORY;
        alg = BCRYPT_RSA_ALG_HANDLE;
        bitlen = 1024;
    }
    else if (!wcsicmp(algid, BCRYPT_ECDSA_P256_ALGORITHM))
    {
        if (!(key = create_key_object(ECDSA_P256, provider))) return NTE_NO_MEMORY;
        alg = BCRYPT_ECDSA_P256_ALG_HANDLE;
        bitlen = 256;
    }
    else if (!wcsicmp(algid, BCRYPT_ECDSA_P384_ALGORITHM))
    {
        if (!(key = create_key_object(ECDSA_P384, provider))) return NTE_NO_MEMORY;
        alg = BCRYPT_ECDSA_P384_ALG_HANDLE;
        bitlen = 384;
    }
    else if (!wcsicmp(algid, BCRYPT_ECDSA_P521_ALGORITHM))
    {
        if (!(key = create_key_object(ECDSA_P521, provider))) return NTE_NO_MEMORY;
        alg = BCRYPT_ECDSA_P521_ALG_HANDLE;
        bitlen = 521;
    }
    else
    {
        FIXME("Algorithm not handled %s\n", wine_dbgstr_w(algid));
        return NTE_NOT_SUPPORTED;
    }

    if ((status = BCryptGenerateKeyPair(alg, &key->handle, bitlen, 0)))
    {
        free(key);
        return map_ntstatus(status);
    }
    set_object_property(&key->obj, NCRYPT_LENGTH_PROPERTY, (BYTE *)&bitlen, sizeof(bitlen));
    set_object_property(&key->obj, BCRYPT_PUBLIC_KEY_LENGTH, (BYTE *)&bitlen, sizeof(bitlen));
    /* stored by NCryptFinalizeKey */
    if (name && (ret = set_key_name(key, name, flags, keyspec)))
    {
        NCryptFreeObject((NCRYPT_HANDLE)key);
        return ret;
    }

    *handle = (NCRYPT_KEY_HANDLE)key;
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptDecrypt(NCRYPT_KEY_HANDLE handle, BYTE *input, DWORD insize, void *padding, BYTE *output,
                                     DWORD outsize, DWORD *result, DWORD flags)
{
    struct key *key = (struct key *)handle;
    NTSTATUS status;

    TRACE("(%#Ix, %p, %lu, %p, %p, %lu, %p, %#lx)\n", handle, input, insize, padding, output, outsize, result, flags);

    if (key->obj.type != KEY) return NTE_INVALID_HANDLE;

    status = BCryptDecrypt(key->handle, input, insize, padding, NULL, 0, output, outsize, result, flags);
    return map_ntstatus(status);
}

SECURITY_STATUS WINAPI NCryptDeleteKey(NCRYPT_KEY_HANDLE handle, DWORD flags)
{
    struct key *key = (struct key *)handle;

    TRACE("(%#Ix, %#lx)\n", handle, flags);

    if (!key || key->obj.type != KEY) return NTE_INVALID_HANDLE;
    if (key->name) delete_stored_key(key->name, key->flags);
    /* deleting also frees the handle */
    return NCryptFreeObject(handle);
}

SECURITY_STATUS WINAPI NCryptEncrypt(NCRYPT_KEY_HANDLE handle, BYTE *input, DWORD insize, void *padding, BYTE *output,
                                     DWORD outsize, DWORD *result, DWORD flags)
{
    struct key *key = (struct key *)handle;
    NTSTATUS status;

    TRACE("(%#Ix, %p, %lu, %p, %p, %lu, %p, %#lx)\n", handle, input, insize, padding, output, outsize, result, flags);

    if (flags & ~(NCRYPT_NO_PADDING_FLAG | NCRYPT_PAD_OAEP_FLAG | NCRYPT_PAD_PKCS1_FLAG | NCRYPT_SILENT_FLAG))
    {
        FIXME("Flags %lx not supported\n", flags);
        return NTE_BAD_FLAGS;
    }
    if (key->obj.type != KEY) return NTE_INVALID_HANDLE;

    status = BCryptEncrypt(key->handle, input, insize, padding, NULL, 0, output, outsize, result, flags);
    return map_ntstatus(status);
}

SECURITY_STATUS WINAPI NCryptEnumAlgorithms(NCRYPT_PROV_HANDLE provider, DWORD alg_ops,
                                            DWORD *alg_count, NCryptAlgorithmName **alg_list, DWORD flags)
{
    FIXME("(%#Ix, %#lx, %p, %p, %#lx): stub\n", provider, alg_ops, alg_count, alg_list, flags);
    return NTE_NOT_SUPPORTED;
}

SECURITY_STATUS WINAPI NCryptEnumKeys(NCRYPT_PROV_HANDLE provider, const WCHAR *scope,
                                      NCryptKeyName **key_name, PVOID *enum_state, DWORD flags)
{
    FIXME("(%#Ix, %p, %p, %p, %#lx): stub\n", provider, scope, key_name, enum_state, flags);
    return NTE_NOT_SUPPORTED;
}

SECURITY_STATUS WINAPI NCryptFinalizeKey(NCRYPT_KEY_HANDLE handle, DWORD flags)
{
    struct key *key = (struct key *)handle;
    DWORD key_length;
    struct object_property *prop;
    NTSTATUS status;

    TRACE("(%#Ix, %#lx)\n", handle, flags);

    if (!key || key->obj.type != KEY) return NTE_INVALID_HANDLE;

    if (!(prop = get_object_property(&key->obj, NCRYPT_LENGTH_PROPERTY))) return NTE_INVALID_HANDLE;
    key_length = *(DWORD *)prop->value;
    status = BCryptSetProperty(key->handle, BCRYPT_KEY_LENGTH, (UCHAR *)&key_length, sizeof(key_length), 0);
    if (status != STATUS_SUCCESS)
    {
        ERR("Error setting key length property\n");
        return map_ntstatus(status);
    }

    status = BCryptFinalizeKeyPair(key->handle, 0);
    if (status != STATUS_SUCCESS)
    {
        ERR("Error finalizing key pair\n");
        return map_ntstatus(status);
    }

    if (key->name)
    {
        SECURITY_STATUS ret;
        /* the key stays usable in this process even when it cannot be stored */
        if ((ret = store_key(key))) ERR("could not store key %s: %#lx\n", wine_dbgstr_w(key->name), ret);
        else TRACE("stored key %s\n", wine_dbgstr_w(key->name));
    }

    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptFreeBuffer(PVOID buf)
{
    FIXME("(%p): stub\n", buf);
    return NTE_NOT_SUPPORTED;
}

SECURITY_STATUS WINAPI NCryptFreeObject(NCRYPT_HANDLE handle)
{
    struct object *object = (struct object *)handle;
    SECURITY_STATUS ret = STATUS_SUCCESS;
    unsigned int i;

    TRACE("(%#Ix)\n", handle);

    if (!object)
    {
        WARN("invalid handle %#Ix\n", handle);
        return NTE_INVALID_HANDLE;
    }

    switch (object->type)
    {
    case KEY:
    {
        struct key *key = (struct key *)object;
        if (key->handle && (ret = map_ntstatus( BCryptDestroyKey(key->handle) ))) return ret;
        free(key->name);
        break;
    }
    case PROVIDER:
        if (InterlockedDecrement(&object->refs)) return 0;
        break;

    default:
        WARN("invalid handle %#Ix\n", handle);
        return NTE_INVALID_HANDLE;
    }

    for (i = 0; i < object->num_properties; i++)
    {
        if (!wcscmp(object->properties[i].key, NCRYPT_PROVIDER_HANDLE_PROPERTY))
            NCryptFreeObject(*(NCRYPT_HANDLE *)object->properties[i].value);

        free(object->properties[i].key);
        free(object->properties[i].value);
    }
    free(object->properties);
    free(object);
    return ret;
}

SECURITY_STATUS WINAPI NCryptGetProperty(NCRYPT_HANDLE handle, const WCHAR *name, BYTE *output,
                                         DWORD outsize, DWORD *result, DWORD flags)
{
    struct object *object = (struct object *)handle;
    const struct object_property *property;

    TRACE("(%#Ix, %s, %p, %lu, %p, %#lx)\n", handle, wine_dbgstr_w(name), output, outsize, result, flags);
    if (flags) FIXME("flags %#lx not supported\n", flags);

    if (!object) return NTE_INVALID_HANDLE;
    if (!(property = get_object_property(object, name))) return NTE_INVALID_PARAMETER;

    *result = property->value_size;
    if (!output) return ERROR_SUCCESS;
    if (outsize < property->value_size) return NTE_BUFFER_TOO_SMALL;

    memcpy(output, property->value, property->value_size);
    if (!wcscmp(name, NCRYPT_PROVIDER_HANDLE_PROPERTY))
        provider_addref(*(NCRYPT_PROV_HANDLE*)property->value);
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptImportKey(NCRYPT_PROV_HANDLE provider, NCRYPT_KEY_HANDLE decrypt_key,
                                       const WCHAR *type, NCryptBufferDesc *params, NCRYPT_KEY_HANDLE *handle,
                                       BYTE *data, DWORD datasize, DWORD flags)
{
    BCRYPT_KEY_BLOB *header = (BCRYPT_KEY_BLOB *)data;
    struct key *key;
    NTSTATUS status;
    ULONG bitlen, i;
    BCRYPT_ALG_HANDLE alg;

    TRACE("(%#Ix, %#Ix, %s, %p, %p, %p, %lu, %#lx)\n", provider, decrypt_key, wine_dbgstr_w(type),
          params, handle, data, datasize, flags);

    if (decrypt_key)
    {
        FIXME("Key blob decryption not implemented\n");
        return NTE_NOT_SUPPORTED;
    }
    if (params)
    {
        for (i = 0; i < params->cBuffers; i++)
            FIXME("unsupported parameter %lu\n", params->pBuffers[i].BufferType);
    }
    if (flags == NCRYPT_SILENT_FLAG)
    {
        FIXME("Silent flag not implemented\n");
    }
    else if (flags)
    {
        WARN("Invalid flags %#lx\n", flags);
        return NTE_BAD_FLAGS;
    }
    if (!header) return NTE_INVALID_PARAMETER;

    switch (header->Magic)
    {
    case BCRYPT_RSAFULLPRIVATE_MAGIC:
    case BCRYPT_RSAPRIVATE_MAGIC:
    case BCRYPT_RSAPUBLIC_MAGIC:
    {
        BCRYPT_RSAKEY_BLOB *rsablob = (BCRYPT_RSAKEY_BLOB *)data;
        if (!(key = create_key_object(RSA, provider))) return NTE_NO_MEMORY;
        alg = BCRYPT_RSA_ALG_HANDLE;
        bitlen = rsablob->BitLength;
        break;
    }
    case BCRYPT_ECDSA_PUBLIC_P256_MAGIC:
    case BCRYPT_ECDSA_PRIVATE_P256_MAGIC:
    {
        if (!(key = create_key_object(ECDSA_P256, provider))) return NTE_NO_MEMORY;
        alg = BCRYPT_ECDSA_P256_ALG_HANDLE;
        bitlen = 256;
        break;
    }
    case BCRYPT_ECDSA_PUBLIC_P384_MAGIC:
    case BCRYPT_ECDSA_PRIVATE_P384_MAGIC:
    {
        if (!(key = create_key_object(ECDSA_P384, provider))) return NTE_NO_MEMORY;
        alg = BCRYPT_ECDSA_P384_ALG_HANDLE;
        bitlen = 384;
        break;
    }
    case BCRYPT_ECDSA_PUBLIC_P521_MAGIC:
    case BCRYPT_ECDSA_PRIVATE_P521_MAGIC:
    {
        if (!(key = create_key_object(ECDSA_P521, provider))) return NTE_NO_MEMORY;
        alg = BCRYPT_ECDSA_P521_ALG_HANDLE;
        bitlen = 521;
        break;
    }
    default:
        FIXME("Unhandled key magic %#lx\n", header->Magic);
        return NTE_INVALID_PARAMETER;
    }

    if ((status = BCryptImportKeyPair(alg, NULL, type, &key->handle, data, datasize, 0)))
    {
        free(key);
        return map_ntstatus(status);
    }

    set_object_property(&key->obj, NCRYPT_LENGTH_PROPERTY, (BYTE *)&bitlen, sizeof(bitlen));
    set_object_property(&key->obj, BCRYPT_PUBLIC_KEY_LENGTH, (BYTE *)&bitlen, sizeof(bitlen));

    *handle = (NCRYPT_KEY_HANDLE)key;
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptExportKey(NCRYPT_KEY_HANDLE handle, NCRYPT_KEY_HANDLE encrypt_key, const WCHAR *type,
                                       NCryptBufferDesc *params, BYTE *output, DWORD output_len, DWORD *ret_len,
                                       DWORD flags)
{
    struct key *key = (struct key *)handle;

    TRACE("(%#Ix, %#Ix, %s, %p, %p, %lu, %p, %#lx)\n", handle, encrypt_key, wine_dbgstr_w(type), params, output,
          output_len, ret_len, flags);

    if (encrypt_key)
    {
        FIXME("Key blob encryption not implemented\n");
        return NTE_NOT_SUPPORTED;
    }
    if (params)
    {
        FIXME("Parameter information not implemented\n");
        return NTE_NOT_SUPPORTED;
    }
    if (flags == NCRYPT_SILENT_FLAG)
    {
        FIXME("Silent flag not implemented\n");
    }

    return map_ntstatus(BCryptExportKey(key->handle, NULL, type, output, output_len, ret_len, 0));
}

SECURITY_STATUS WINAPI NCryptIsAlgSupported(NCRYPT_PROV_HANDLE provider, const WCHAR *algid, DWORD flags)
{
    static const ULONG supported = BCRYPT_CIPHER_OPERATION |\
                                   BCRYPT_ASYMMETRIC_ENCRYPTION_OPERATION |\
                                   BCRYPT_SIGNATURE_OPERATION |\
                                   BCRYPT_SECRET_AGREEMENT_OPERATION;
    BCRYPT_ALGORITHM_IDENTIFIER *list;
    ULONG i, count;
    NTSTATUS status;

    TRACE("(%#Ix, %s, %#lx)\n", provider, wine_dbgstr_w(algid), flags);

    if (!provider) return NTE_INVALID_HANDLE;
    if (!algid) return HRESULT_FROM_WIN32(RPC_X_NULL_REF_POINTER);
    if (flags == NCRYPT_SILENT_FLAG)
    {
        FIXME("Silent flag not implemented\n");
    }
    else if (flags)
    {
        WARN("Invalid flags %#lx\n", flags);
        return NTE_BAD_FLAGS;
    }
    if (!lstrcmpiW(BCRYPT_RSA_SIGN_ALGORITHM, algid)) return NTE_NOT_SUPPORTED;

    status = BCryptEnumAlgorithms(supported, &count, &list, 0);
    if (status != STATUS_SUCCESS)
    {
        ERR("Error retrieving algorithm list %#lx\n", status);
        return map_ntstatus(status);
    }

    status = STATUS_NOT_SUPPORTED;
    for (i = 0; i < count; i++)
    {
        if (!lstrcmpiW(list[i].pszName, algid))
        {
            status = STATUS_SUCCESS;
            break;
        }
    }

    BCryptFreeBuffer(list);
    return map_ntstatus(status);
}

BOOL WINAPI NCryptIsKeyHandle(NCRYPT_KEY_HANDLE hKey)
{
    FIXME("(%#Ix): stub\n", hKey);
    return FALSE;
}

SECURITY_STATUS WINAPI NCryptOpenKey(NCRYPT_PROV_HANDLE provider, NCRYPT_KEY_HANDLE *handle,
                                     const WCHAR *name, DWORD keyspec, DWORD flags)
{
    struct key *key;
    SECURITY_STATUS ret;

    TRACE("(%#Ix, %p, %s, %#lx, %#lx)\n", provider, handle, wine_dbgstr_w(name), keyspec, flags);

    if (!provider) return NTE_INVALID_HANDLE;
    if (!handle || !name) return NTE_INVALID_PARAMETER;
    if (flags & ~(NCRYPT_MACHINE_KEY_FLAG | NCRYPT_SILENT_FLAG)) FIXME("flags %#lx not supported\n", flags);

    /* NTE_BAD_KEYSET when there is no such key: callers then create it */
    if ((ret = load_key(provider, name, keyspec, flags, &key))) return ret;
    *handle = (NCRYPT_KEY_HANDLE)key;
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptOpenStorageProvider(NCRYPT_PROV_HANDLE *handle, const WCHAR *name, DWORD flags)
{
    struct provider *provider;

    FIXME("(%p, %s, %#lx): stub\n", handle, wine_dbgstr_w(name), flags);

    if (!(provider = allocate_provider()))
    {
        ERR("Error allocating memory.\n");
        return NTE_NO_MEMORY;
    }
    *handle = (NCRYPT_PROV_HANDLE)provider;
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptSetProperty(NCRYPT_HANDLE handle, const WCHAR *name, BYTE *input, DWORD insize, DWORD flags)
{
    struct object *object = (struct object *)handle;

    TRACE("(%#Ix, %s, %p, %lu, %#lx)\n", handle, wine_dbgstr_w(name), input, insize, flags);
    if (flags) FIXME("flags %#lx not supported\n", flags);

    if (!object) return NTE_INVALID_HANDLE;
    if (!wcscmp(name, NCRYPT_PROVIDER_HANDLE_PROPERTY)) return NTE_NOT_SUPPORTED;
    return set_object_property(object, name, input, insize);
}

SECURITY_STATUS WINAPI NCryptSignHash(NCRYPT_KEY_HANDLE handle, void *padding, BYTE *value, DWORD value_len,
                                      BYTE *sig, DWORD sig_len, DWORD *ret_len, DWORD flags)
{
    struct key *key = (struct key *)handle;

    TRACE("(%#Ix, %p, %p, %lu, %p, %lu, %#lx)\n", handle, padding, value, value_len, sig, sig_len, flags);
    if (flags & NCRYPT_SILENT_FLAG) FIXME("Silent flag not implemented\n");

    if (!key || key->obj.type != KEY) return NTE_INVALID_HANDLE;

    return map_ntstatus(BCryptSignHash(key->handle, padding, value, value_len, sig, sig_len, ret_len,
                                       flags & ~NCRYPT_SILENT_FLAG));
}

SECURITY_STATUS WINAPI NCryptVerifySignature(NCRYPT_KEY_HANDLE handle, void *padding, BYTE *hash, DWORD hash_size,
                                             BYTE *signature, DWORD signature_size, DWORD flags)
{
    struct key *key = (struct key *)handle;

    TRACE("(%#Ix, %p, %p, %lu, %p, %lu, %#lx)\n", handle, padding, hash, hash_size, signature,
          signature_size, flags);

    if (!hash_size || !signature_size) return NTE_INVALID_PARAMETER;
    if (!hash || !signature) return HRESULT_FROM_WIN32(RPC_X_NULL_REF_POINTER);
    if (!handle || key->obj.type != KEY) return NTE_INVALID_HANDLE;

    if (key->algid < RSA)
    {
        FIXME("Symmetric keys not supported.\n");
        return NTE_NOT_SUPPORTED;
    }

    return map_ntstatus(BCryptVerifySignature(key->handle, padding, hash, hash_size, signature, signature_size, flags));
}
