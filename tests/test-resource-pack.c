/* test-resource-pack.c
 *
 * Copyright 2025 Zach Podbielniak
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Unit tests for GrlResourceChunkInfo and GrlResourcePack.
 *
 * The packs that the GrlResourcePack tests open are written here, byte by
 * byte, since most of them are packs that no packer would write.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <unistd.h>
#include <string.h>
#include "src/resources/grl-resource-pack.h"
#include "src/resources/grl-resource-chunk-info.h"
#include "src/resources/grl-resource-enums.h"

/*
 * =============================================================================
 * GrlResourceChunkInfo Tests
 * =============================================================================
 */

static void
test_resource_chunk_info_type (void)
{
    GType type = grl_resource_chunk_info_get_type ();

    g_assert_true (type != G_TYPE_INVALID);
    g_assert_cmpstr (g_type_name (type), ==, "GrlResourceChunkInfo");
}

static void
test_resource_chunk_info_new (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;

    info = grl_resource_chunk_info_new ();

    g_assert_nonnull (info);
}

static void
test_resource_chunk_info_copy (void)
{
    g_autoptr(GrlResourceChunkInfo) info1 = NULL;
    g_autoptr(GrlResourceChunkInfo) info2 = NULL;

    info1 = grl_resource_chunk_info_new ();
    info1->id = 12345;
    info1->packed_size = 1024;
    info1->base_size = 2048;
    info1->compression_type = GRL_RESOURCE_COMP_DEFLATE;
    info1->cipher_type = GRL_RESOURCE_CIPHER_NONE;

    info2 = grl_resource_chunk_info_copy (info1);

    g_assert_nonnull (info2);
    g_assert_true (info1 != info2);
    g_assert_cmpuint (info1->id, ==, info2->id);
    g_assert_cmpuint (info1->packed_size, ==, info2->packed_size);
    g_assert_cmpuint (info1->base_size, ==, info2->base_size);
}

static void
test_resource_chunk_info_free_null (void)
{
    /* Should not crash when passed NULL */
    grl_resource_chunk_info_free (NULL);
}

static void
test_resource_chunk_info_get_type_string (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;
    g_autofree gchar *type_string = NULL;

    info = grl_resource_chunk_info_new ();
    info->type[0] = 'I';
    info->type[1] = 'M';
    info->type[2] = 'G';
    info->type[3] = 'D';

    type_string = grl_resource_chunk_info_get_type_string (info);

    g_assert_nonnull (type_string);
    g_assert_cmpstr (type_string, ==, "IMGD");
}

static void
test_resource_chunk_info_get_data_type (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;
    GrlResourceDataType data_type;

    info = grl_resource_chunk_info_new ();
    /* Default newly-created chunk info should return a valid data type */
    data_type = grl_resource_chunk_info_get_data_type (info);

    /* Just verify the function is callable and returns a valid enum value */
    g_assert_true (data_type >= GRL_RESOURCE_DATA_NULL);
}

static void
test_resource_chunk_info_get_compression_none (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;
    GrlResourceCompressionType comp;

    info = grl_resource_chunk_info_new ();
    info->compression_type = GRL_RESOURCE_COMP_NONE;

    comp = grl_resource_chunk_info_get_compression (info);

    g_assert_cmpint (comp, ==, GRL_RESOURCE_COMP_NONE);
}

static void
test_resource_chunk_info_get_compression_deflate (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;
    GrlResourceCompressionType comp;

    info = grl_resource_chunk_info_new ();
    info->compression_type = GRL_RESOURCE_COMP_DEFLATE;

    comp = grl_resource_chunk_info_get_compression (info);

    g_assert_cmpint (comp, ==, GRL_RESOURCE_COMP_DEFLATE);
}

static void
test_resource_chunk_info_get_compression_lz4 (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;
    GrlResourceCompressionType comp;

    info = grl_resource_chunk_info_new ();
    info->compression_type = GRL_RESOURCE_COMP_LZ4;

    comp = grl_resource_chunk_info_get_compression (info);

    g_assert_cmpint (comp, ==, GRL_RESOURCE_COMP_LZ4);
}

static void
test_resource_chunk_info_get_cipher_none (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;
    GrlResourceCipherType cipher;

    info = grl_resource_chunk_info_new ();
    info->cipher_type = GRL_RESOURCE_CIPHER_NONE;

    cipher = grl_resource_chunk_info_get_cipher (info);

    g_assert_cmpint (cipher, ==, GRL_RESOURCE_CIPHER_NONE);
}

static void
test_resource_chunk_info_get_cipher_aes (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;
    GrlResourceCipherType cipher;

    info = grl_resource_chunk_info_new ();
    info->cipher_type = GRL_RESOURCE_CIPHER_AES;

    cipher = grl_resource_chunk_info_get_cipher (info);

    g_assert_cmpint (cipher, ==, GRL_RESOURCE_CIPHER_AES);
}

static void
test_resource_chunk_info_has_next_false (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;

    info = grl_resource_chunk_info_new ();
    info->next_offset = 0;

    g_assert_false (grl_resource_chunk_info_has_next (info));
}

static void
test_resource_chunk_info_has_next_true (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;

    info = grl_resource_chunk_info_new ();
    info->next_offset = 1024;

    g_assert_true (grl_resource_chunk_info_has_next (info));
}

static void
test_resource_chunk_info_is_compressed_false (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;

    info = grl_resource_chunk_info_new ();
    info->compression_type = GRL_RESOURCE_COMP_NONE;

    g_assert_false (grl_resource_chunk_info_is_compressed (info));
}

static void
test_resource_chunk_info_is_compressed_true (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;

    info = grl_resource_chunk_info_new ();
    info->compression_type = GRL_RESOURCE_COMP_DEFLATE;

    g_assert_true (grl_resource_chunk_info_is_compressed (info));
}

static void
test_resource_chunk_info_is_encrypted_false (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;

    info = grl_resource_chunk_info_new ();
    info->cipher_type = GRL_RESOURCE_CIPHER_NONE;

    g_assert_false (grl_resource_chunk_info_is_encrypted (info));
}

static void
test_resource_chunk_info_is_encrypted_true (void)
{
    g_autoptr(GrlResourceChunkInfo) info = NULL;

    info = grl_resource_chunk_info_new ();
    info->cipher_type = GRL_RESOURCE_CIPHER_XCHACHA20;

    g_assert_true (grl_resource_chunk_info_is_encrypted (info));
}

/*
 * =============================================================================
 * Enum GType Tests
 * =============================================================================
 */

static void
test_resource_data_type_enum (void)
{
    GType type = grl_resource_data_type_get_type ();

    g_assert_true (type != G_TYPE_INVALID);
    g_assert_cmpstr (g_type_name (type), ==, "GrlResourceDataType");
}

static void
test_resource_compression_type_enum (void)
{
    GType type = grl_resource_compression_type_get_type ();

    g_assert_true (type != G_TYPE_INVALID);
    g_assert_cmpstr (g_type_name (type), ==, "GrlResourceCompressionType");
}

static void
test_resource_cipher_type_enum (void)
{
    GType type = grl_resource_cipher_type_get_type ();

    g_assert_true (type != G_TYPE_INVALID);
    g_assert_cmpstr (g_type_name (type), ==, "GrlResourceCipherType");
}

/*
 * =============================================================================
 * GrlResourcePack GType Test
 * =============================================================================
 */

static void
test_resource_pack_type (void)
{
    GType type = grl_resource_pack_get_type ();

    g_assert_true (type != G_TYPE_INVALID);
    g_assert_cmpstr (g_type_name (type), ==, "GrlResourcePack");
}

static void
test_resource_pack_type_is_object (void)
{
    GType type = grl_resource_pack_get_type ();

    g_assert_true (g_type_is_a (type, G_TYPE_OBJECT));
}

static void
test_resource_pack_type_not_abstract (void)
{
    GType type = grl_resource_pack_get_type ();

    /* GrlResourcePack can be instantiated (not abstract) */
    g_assert_false (G_TYPE_IS_ABSTRACT (type));
}

static void
test_resource_pack_error_quark (void)
{
    GQuark quark = grl_resource_pack_error_quark ();

    g_assert_true (quark != 0);
}

/*
 * =============================================================================
 * CRC32 Utility Test
 * =============================================================================
 */

static void
test_resource_pack_compute_crc32 (void)
{
    const guint8 data[] = { 0x48, 0x65, 0x6C, 0x6C, 0x6F }; /* "Hello" */
    guint32 crc;

    crc = grl_resource_pack_compute_crc32 (data, 5);

    /* CRC32 should be non-zero for non-empty data */
    g_assert_cmpuint (crc, !=, 0);
}

static void
test_resource_pack_compute_crc32_same_data (void)
{
    const guint8 data1[] = { 0x01, 0x02, 0x03, 0x04 };
    const guint8 data2[] = { 0x01, 0x02, 0x03, 0x04 };
    guint32 crc1, crc2;

    crc1 = grl_resource_pack_compute_crc32 (data1, 4);
    crc2 = grl_resource_pack_compute_crc32 (data2, 4);

    g_assert_cmpuint (crc1, ==, crc2);
}

static void
test_resource_pack_compute_crc32_different_data (void)
{
    const guint8 data1[] = { 0x01, 0x02, 0x03, 0x04 };
    const guint8 data2[] = { 0x04, 0x03, 0x02, 0x01 };
    guint32 crc1, crc2;

    crc1 = grl_resource_pack_compute_crc32 (data1, 4);
    crc2 = grl_resource_pack_compute_crc32 (data2, 4);

    g_assert_cmpuint (crc1, !=, crc2);
}

/*
 * =============================================================================
 * Opening packs, sound and crafted
 * =============================================================================
 */

static void
put_u32 (GByteArray *bytes,
         guint32     value)
{
    g_byte_array_append (bytes, (const guint8 *)&value, sizeof (value));
}

static void
put_u16 (GByteArray *bytes,
         guint16     value)
{
    g_byte_array_append (bytes, (const guint8 *)&value, sizeof (value));
}

/*
 * One chunk: its header, then @payload.  The CRC is right, as an attacker
 * would make it; the packed size is what the payload has plus @packed_extra.
 */
static void
put_chunk (GByteArray  *file,
           const gchar *type,
           guint32      id,
           guint8       comp,
           guint8       cipher,
           guint32      base_size,
           gint         packed_extra,
           GByteArray  *payload)
{
    guint8 algorithms[2];

    algorithms[0] = comp;
    algorithms[1] = cipher;
    g_byte_array_append (file, (const guint8 *)type, 4);
    put_u32 (file, id);
    g_byte_array_append (file, algorithms, 2);
    put_u16 (file, 0);
    put_u32 (file, payload->len + packed_extra);
    put_u32 (file, base_size);
    put_u32 (file, 0);
    put_u32 (file, 0);
    put_u32 (file, grl_resource_pack_compute_crc32 (payload->data, payload->len));
    g_byte_array_append (file, payload->data, payload->len);
}

static GByteArray *
begin_pack (guint16 chunk_count,
            guint32 cd_offset)
{
    GByteArray *file;

    file = g_byte_array_new ();
    g_byte_array_append (file, (const guint8 *)"rres", 4);
    put_u16 (file, 100);
    put_u16 (file, chunk_count);
    put_u32 (file, cd_offset);
    put_u32 (file, 0);

    return file;
}

/* writes @file (consumed) to a temporary file and opens it as a pack */
static GrlResourcePack *
open_pack (GByteArray  *file,
           GError     **error)
{
    GrlResourcePack *pack;
    GError *write_error = NULL;
    gchar *path;
    gint fd;

    fd = g_file_open_tmp ("grl-pack-XXXXXX.rres", &path, &write_error);
    g_assert_no_error (write_error);
    close (fd);
    g_file_set_contents (path, (const gchar *)file->data, file->len, &write_error);
    g_assert_no_error (write_error);
    g_byte_array_unref (file);

    pack = grl_resource_pack_new (path, error);

    /* a pack that opened reads its file again: it is removed at the end */
    if (pack != NULL)
        g_object_set_data_full (G_OBJECT (pack), "path", path, g_free);
    else
    {
        g_unlink (path);
        g_free (path);
    }

    return pack;
}

static void
close_pack (GrlResourcePack *pack)
{
    g_unlink (g_object_get_data (G_OBJECT (pack), "path"));
    g_object_unref (pack);
}

/* a data chunk's payload: no properties, then @text */
static GByteArray *
text_payload (guint32      prop_count,
              const gchar *text)
{
    GByteArray *payload;

    payload = g_byte_array_new ();
    put_u32 (payload, prop_count);
    g_byte_array_append (payload, (const guint8 *)text, strlen (text));

    return payload;
}

/* a directory of one entry whose name is stated to be @name_size bytes */
static GByteArray *
directory_payload (guint32 count,
                   guint32 id,
                   guint32 name_size,
                   guint32 name_bytes)
{
    GByteArray *payload;
    guint32 i;

    payload = g_byte_array_new ();
    put_u32 (payload, 1);
    put_u32 (payload, count);
    put_u32 (payload, id);
    put_u32 (payload, 0);
    put_u32 (payload, 0);
    put_u32 (payload, name_size);
    for (i = 0; i < name_bytes; i++)
        g_byte_array_append (payload, (const guint8 *)"a", 1);

    return payload;
}

static void
test_resource_pack_open_and_load (void)
{
    g_autoptr(GByteArray) first = text_payload (0, "hello");
    g_autoptr(GByteArray) empty = text_payload (0, "");
    g_autoptr(GByteArray) directory = directory_payload (1, 7, 4, 3);
    g_autoptr(GError) error = NULL;
    g_autofree guint8 *data = NULL;
    g_autofree guint8 *nothing = NULL;
    g_autofree gchar *name = NULL;
    GByteArray *file;
    GrlResourcePack *pack;
    gsize size;

    /* the terminator of the name */
    g_byte_array_append (directory, (const guint8 *)"", 1);

    /* two chunks of 32 + 9 and 32 + 4 bytes, then the directory */
    file = begin_pack (2, 77);
    put_chunk (file, "RAWD", 7, 0, 0, first->len, 0, first);
    put_chunk (file, "RAWD", 8, 0, 0, empty->len, 0, empty);
    put_chunk (file, "CDIR", 1, 0, 0, directory->len, 0, directory);

    pack = open_pack (file, &error);
    g_assert_no_error (error);
    g_assert_nonnull (pack);
    g_assert_true (grl_resource_pack_has_central_directory (pack));
    g_assert_cmpuint (grl_resource_pack_get_entry_count (pack), ==, 1);
    name = grl_resource_pack_get_entry_filename (pack, 0);
    g_assert_cmpstr (name, ==, "aaa");

    data = grl_resource_pack_load_raw_by_name (pack, "aaa", &size, &error);
    g_assert_no_error (error);
    g_assert_cmpmem (data, size, "hello", 5);

    /* an empty resource is one, not a failure without an error */
    nothing = grl_resource_pack_load_plain (pack, 8, &size, &error);
    g_assert_no_error (error);
    g_assert_nonnull (nothing);
    g_assert_cmpuint (size, ==, 0);

    g_assert_null (grl_resource_pack_load_raw (pack, 99, &size, &error));
    g_assert_error (error, GRL_RESOURCE_PACK_ERROR,
                    GRL_RESOURCE_PACK_ERROR_RESOURCE_NOT_FOUND);

    close_pack (pack);
}

/*
 * A directory that says more than it holds is refused before rres.h reads
 * it: every one of these made it write or read outside its memory.
 */
static void
test_resource_pack_crafted_directory (void)
{
    static const struct
    {
        guint32 count;
        guint32 name_size;
        guint32 name_bytes;
        guint32 prop_count;
        gint    base_extra;
        gint    packed_extra;
        guint8  comp;
        guint32 crc_xor;
    } cases[] = {
        { 1, 100000, 100000, 1, 0, 0, 0, 0 },     /* a name longer than its field */
        { 1, 1024, 1024, 1, 0, 0, 0, 0 },         /* one without a terminator */
        { 1, 64, 3, 1, 0, 0, 0, 0 },              /* one longer than the data */
        { 1, G_MAXUINT32, 3, 1, 0, 0, 0, 0 },
        { 5000, 3, 3, 1, 0, 0, 0, 0 },            /* more entries than there are */
        { 1, 3, 3, 1000, 0, 0, 0, 0 },            /* more properties than data */
        { 1, 3, 3, 0x40000000, 0, 0, 0, 0 },      /* whose size overflows */
        { 1, 3, 3, 0, 0, 0, 0, 0 },               /* no number of entries */
        { 1, 3, 3, 1, 4096, 0, 0, 0 },            /* larger unpacked than packed */
        { 1, 3, 3, 1, -20, 0, 0, 0 },             /* base size without the entry */
        { 1, 3, 3, 1, 0, 4096, 0, 0 },            /* larger than the file */
        { 1, 3, 3, 1, 0, 0, 1, 0 },               /* compressed */
        { 1, 3, 3, 1, 0, 0, 0, 1 }                /* the wrong CRC */
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
        g_autoptr(GByteArray) payload = NULL;
        g_autoptr(GError) error = NULL;
        GByteArray *file;
        GrlResourcePack *pack;

        payload = directory_payload (cases[i].count, 7, cases[i].name_size,
                                     cases[i].name_bytes);
        memcpy (payload->data, &cases[i].prop_count, 4);

        /* directly after the file header: one chunk before it, of no size */
        file = begin_pack (0, 4);
        put_u32 (file, 0);
        put_chunk (file, "CDIR", 1, cases[i].comp, 0,
                   payload->len + cases[i].base_extra,
                   cases[i].packed_extra, payload);
        file->data[16 + 4 + 28] ^= (guint8)cases[i].crc_xor;

        g_test_message ("case %u", i);
        pack = open_pack (file, &error);
        g_assert_null (pack);
        g_assert_error (error, GRL_RESOURCE_PACK_ERROR,
                        GRL_RESOURCE_PACK_ERROR_CORRUPTED_DATA);
    }
}

/* an offset that leads to no directory is a pack without names */
static void
test_resource_pack_no_directory (void)
{
    static const guint32 offsets[] = { 4, 4000, G_MAXUINT32 };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (offsets); i++)
    {
        g_autoptr(GByteArray) payload = text_payload (0, "hello");
        g_autoptr(GError) error = NULL;
        g_autofree guint8 *data = NULL;
        GByteArray *file;
        GrlResourcePack *pack;
        gsize size;

        file = begin_pack (1, offsets[i]);
        put_chunk (file, "RAWD", 7, 0, 0, payload->len, 0, payload);
        pack = open_pack (file, &error);
        g_assert_no_error (error);
        g_assert_nonnull (pack);
        g_assert_false (grl_resource_pack_has_central_directory (pack));

        data = grl_resource_pack_load_raw (pack, 7, &size, &error);
        g_assert_no_error (error);
        g_assert_cmpmem (data, size, "hello", 5);
        close_pack (pack);
    }
}

/* a chunk whose sizes do not fit in it is refused, by its own error */
static void
test_resource_pack_crafted_chunk (void)
{
    static const struct
    {
        guint32 prop_count;
        gint    base_extra;
        gint    packed_extra;
    } cases[] = {
        { 1000, 0, 0 },            /* more properties than data */
        { 0x40000000, 0, 0 },      /* whose size overflows */
        { 0, 4096, 0 },            /* more data than was packed */
        { 0, -8, 0 },              /* a base size smaller than the header */
        { 0, 0, 4096 }             /* more than the file has */
    };
    g_autoptr(GByteArray) short_payload = g_byte_array_new ();
    g_autoptr(GError) error = NULL;
    GByteArray *file;
    GrlResourcePack *pack;
    gsize size;
    guint i;

    for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
        g_autoptr(GByteArray) payload = text_payload (cases[i].prop_count, "hello");

        file = begin_pack (1, 0);
        put_chunk (file, "RAWD", 7, 0, 0, payload->len + cases[i].base_extra,
                   cases[i].packed_extra, payload);
        pack = open_pack (file, &error);
        g_assert_no_error (error);
        g_assert_nonnull (pack);

        g_test_message ("case %u", i);
        g_assert_null (grl_resource_pack_load_raw (pack, 7, &size, &error));
        g_assert_error (error, GRL_RESOURCE_PACK_ERROR,
                        GRL_RESOURCE_PACK_ERROR_CORRUPTED_DATA);
        g_assert_cmpuint (size, ==, 0);
        g_clear_error (&error);
        close_pack (pack);
    }

    /* two bytes, where the number of properties needs four */
    g_byte_array_append (short_payload, (const guint8 *)"ab", 2);
    file = begin_pack (1, 0);
    put_chunk (file, "RAWD", 7, 0, 0, 2, 0, short_payload);
    pack = open_pack (file, &error);
    g_assert_no_error (error);
    g_assert_null (grl_resource_pack_load_raw (pack, 7, &size, &error));
    g_assert_error (error, GRL_RESOURCE_PACK_ERROR,
                    GRL_RESOURCE_PACK_ERROR_CORRUPTED_DATA);
    close_pack (pack);
}

/* packed data is given out as such, and refused where it would be decoded */
static void
test_resource_pack_packed_chunk (void)
{
    g_autoptr(GByteArray) payload = text_payload (0x40000000, "packed");
    g_autoptr(GError) error = NULL;
    g_autofree guint8 *data = NULL;
    GByteArray *file;
    GrlResourcePack *pack;
    gsize size;

    file = begin_pack (2, 0);
    put_chunk (file, "RAWD", 7, 1, 0, 50000, 0, payload);
    put_chunk (file, "RAWD", 8, 0, 1, 50000, 0, payload);
    pack = open_pack (file, &error);
    g_assert_no_error (error);

    data = grl_resource_pack_load_raw (pack, 7, &size, &error);
    g_assert_no_error (error);
    g_assert_cmpmem (data, size, payload->data, payload->len);

    g_assert_null (grl_resource_pack_load_plain (pack, 7, &size, &error));
    g_assert_error (error, GRL_RESOURCE_PACK_ERROR,
                    GRL_RESOURCE_PACK_ERROR_NOT_SUPPORTED);
    g_clear_error (&error);
    g_assert_null (grl_resource_pack_load_plain (pack, 8, &size, &error));
    g_assert_error (error, GRL_RESOURCE_PACK_ERROR,
                    GRL_RESOURCE_PACK_ERROR_NOT_SUPPORTED);

    close_pack (pack);
}

/*
 * Test registration
 */

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    /* GrlResourceChunkInfo */
    g_test_add_func ("/resource-chunk-info/type", test_resource_chunk_info_type);
    g_test_add_func ("/resource-chunk-info/new", test_resource_chunk_info_new);
    g_test_add_func ("/resource-chunk-info/copy", test_resource_chunk_info_copy);
    g_test_add_func ("/resource-chunk-info/free-null", test_resource_chunk_info_free_null);
    g_test_add_func ("/resource-chunk-info/get-type-string", test_resource_chunk_info_get_type_string);
    g_test_add_func ("/resource-chunk-info/get-data-type", test_resource_chunk_info_get_data_type);
    g_test_add_func ("/resource-chunk-info/get-compression-none", test_resource_chunk_info_get_compression_none);
    g_test_add_func ("/resource-chunk-info/get-compression-deflate", test_resource_chunk_info_get_compression_deflate);
    g_test_add_func ("/resource-chunk-info/get-compression-lz4", test_resource_chunk_info_get_compression_lz4);
    g_test_add_func ("/resource-chunk-info/get-cipher-none", test_resource_chunk_info_get_cipher_none);
    g_test_add_func ("/resource-chunk-info/get-cipher-aes", test_resource_chunk_info_get_cipher_aes);
    g_test_add_func ("/resource-chunk-info/has-next-false", test_resource_chunk_info_has_next_false);
    g_test_add_func ("/resource-chunk-info/has-next-true", test_resource_chunk_info_has_next_true);
    g_test_add_func ("/resource-chunk-info/is-compressed-false", test_resource_chunk_info_is_compressed_false);
    g_test_add_func ("/resource-chunk-info/is-compressed-true", test_resource_chunk_info_is_compressed_true);
    g_test_add_func ("/resource-chunk-info/is-encrypted-false", test_resource_chunk_info_is_encrypted_false);
    g_test_add_func ("/resource-chunk-info/is-encrypted-true", test_resource_chunk_info_is_encrypted_true);

    /* Enum types */
    g_test_add_func ("/resource-enums/data-type", test_resource_data_type_enum);
    g_test_add_func ("/resource-enums/compression-type", test_resource_compression_type_enum);
    g_test_add_func ("/resource-enums/cipher-type", test_resource_cipher_type_enum);

    /* GrlResourcePack GType */
    g_test_add_func ("/resource-pack/type", test_resource_pack_type);
    g_test_add_func ("/resource-pack/type-is-object", test_resource_pack_type_is_object);
    g_test_add_func ("/resource-pack/type-not-abstract", test_resource_pack_type_not_abstract);
    g_test_add_func ("/resource-pack/error-quark", test_resource_pack_error_quark);

    /* CRC32 utility */
    g_test_add_func ("/resource-pack/compute-crc32", test_resource_pack_compute_crc32);
    g_test_add_func ("/resource-pack/compute-crc32-same-data", test_resource_pack_compute_crc32_same_data);
    g_test_add_func ("/resource-pack/compute-crc32-different-data", test_resource_pack_compute_crc32_different_data);

    /* Packs */
    g_test_add_func ("/resource-pack/open-and-load", test_resource_pack_open_and_load);
    g_test_add_func ("/resource-pack/crafted-directory", test_resource_pack_crafted_directory);
    g_test_add_func ("/resource-pack/no-directory", test_resource_pack_no_directory);
    g_test_add_func ("/resource-pack/crafted-chunk", test_resource_pack_crafted_chunk);
    g_test_add_func ("/resource-pack/packed-chunk", test_resource_pack_packed_chunk);

    return g_test_run ();
}
