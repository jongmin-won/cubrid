/*
 *
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 */

//
// privilege_sr.cpp - the server's own judgement of the privileges a plan was compiled with
//

#include "privilege_sr.hpp"

#include "db_set.h"
#include "dbtype.h"
#include "error_manager.h"
#include "heap_attrinfo.h"
#include "heap_file.h"
#include "lock_manager.h"
#include "log_impl.h"
#include "memory_alloc.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "object_representation_sr.h"
#include "oid.h"
#include "query_list.h"
#include "set_object.h"
#include "transaction_transient.hpp"
#include "xasl.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <ctime>
#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* the length of an entry of _db_authorization.grants and where its parts are (GRANT_ENTRY_* on the client) */
static const int GRANT_LENGTH = 4;
static const int GRANT_TYPE = 0;
static const int GRANT_OBJECT = 1;
static const int GRANT_BITS = 3;

/* how many lists a connection remembers */
static const size_t PASSED_PRIVILEGES_MAX = 1000;

/* Moves right after each commit that took privileges away. It starts from the server start time, so that a number
 * read before a restart is never the number of now. */
static std::atomic<INT64> privilege_Reduction_number { (INT64) time (NULL) << 20};

/* an attribute of a catalog class, whose id is looked up once */
struct privilege_attribute
{
  int class_id;
  const char *name;
  std::atomic<ATTR_ID> id;
};

static privilege_attribute privilege_Grants_attr = { OID_CACHE_AUTH_CLASS_ID, "grants", {NULL_ATTRID} };
static privilege_attribute privilege_Groups_attr = { OID_CACHE_USER_CLASS_ID, "groups", {NULL_ATTRID} };
static privilege_attribute privilege_Server_owner_attr = { OID_CACHE_DB_SERVER_CLASS_ID, "owner", {NULL_ATTRID} };
static privilege_attribute privilege_Procedure_owner_attr = { OID_CACHE_STORED_PROC_CLASS_ID, "owner", {NULL_ATTRID} };
static privilege_attribute privilege_Package_owner_attr = { OID_CACHE_PACKAGE_CLASS_ID, "owner", {NULL_ATTRID} };
static privilege_attribute privilege_Authorization_attr = { OID_CACHE_USER_CLASS_ID, "authorization", {NULL_ATTRID} };
static privilege_attribute privilege_User_name_attr = { OID_CACHE_USER_CLASS_ID, "name", {NULL_ATTRID} };

/*
 * privilege_find_attribute () - look the id of a catalog attribute up in the class record
 *   return: error code
 */
static int
privilege_find_attribute (THREAD_ENTRY *thread_p, const OID *class_oid, privilege_attribute &attr)
{
  HEAP_SCANCACHE scan;
  RECDES class_record = RECDES_INITIALIZER;
  HEAP_CACHE_ATTRINFO attr_info;
  int error_code;

  if (attr.id != NULL_ATTRID)
    {
      return NO_ERROR;
    }

  error_code = heap_scancache_quick_start_with_class_oid (thread_p, &scan, (OID *) class_oid);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  if (heap_get_class_record (thread_p, class_oid, &class_record, &scan, COPY) != S_SUCCESS)
    {
      ASSERT_ERROR_AND_SET (error_code);
      (void) heap_scancache_end (thread_p, &scan);
      return error_code;
    }

  error_code = heap_attrinfo_start (thread_p, class_oid, -1, NULL, &attr_info);
  if (error_code != NO_ERROR)
    {
      (void) heap_scancache_end (thread_p, &scan);
      return error_code;
    }

  for (int i = 0; i < attr_info.num_values && attr.id == NULL_ATTRID; i++)
    {
      char *name = NULL;
      int alloced = 0;

      error_code = or_get_attrname (&class_record, attr_info.values[i].attrid, &name, &alloced);
      if (error_code != NO_ERROR)
	{
	  break;
	}
      if (name != NULL && strcmp (name, attr.name) == 0)
	{
	  attr.id = attr_info.values[i].attrid;
	}
      if (name != NULL && alloced)
	{
	  db_private_free_and_init (thread_p, name);
	}
    }

  heap_attrinfo_end (thread_p, &attr_info);
  (void) heap_scancache_end (thread_p, &scan);

  if (error_code == NO_ERROR && attr.id == NULL_ATTRID)
    {
      error_code = ER_CT_UNKNOWN_ATTRID;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, NULL_ATTRID);
    }
  return error_code;
}

/*
 * privilege_attribute_reader - one attribute of one version of a catalog row
 */
class privilege_attribute_reader
{
  public:
    privilege_attribute_reader (THREAD_ENTRY *thread_p)
      : m_thread_p (thread_p)
      , m_started (false)
    {
    }

    ~privilege_attribute_reader ()
    {
      if (m_started)
	{
	  heap_attrinfo_end (m_thread_p, &m_attr_info);
	}
    }

    int read (const OID *class_oid, OID *oid, RECDES *recdes, privilege_attribute &attr)
    {
      int error_code = privilege_find_attribute (m_thread_p, class_oid, attr);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}

      ATTR_ID id = attr.id;
      error_code = heap_attrinfo_start (m_thread_p, class_oid, 1, &id, &m_attr_info);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      m_started = true;

      error_code = heap_attrinfo_read_dbvalues (m_thread_p, oid, recdes, &m_attr_info);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      m_value = heap_attrinfo_access (id, &m_attr_info);
      return NO_ERROR;
    }

    /* NULL if the attribute has no set */
    DB_COLLECTION *get_set () const
    {
      return DB_IS_NULL (m_value) ? NULL : db_get_set (m_value);
    }

    /* NULL if the attribute has no object */
    const OID *get_oid () const
    {
      return DB_IS_NULL (m_value) ? NULL : db_get_oid (m_value);
    }

    /* NULL if the attribute has no string */
    const char *get_string () const
    {
      return DB_IS_NULL (m_value) ? NULL : db_get_string (m_value);
    }

  private:
    THREAD_ENTRY *m_thread_p;
    bool m_started;
    HEAP_CACHE_ATTRINFO m_attr_info;
    DB_VALUE *m_value;
};

/* an entry of a grants set */
struct privilege_grant
{
  int type;
  OID object;				/* NULL OID for a system object */
  int bits;
};

/*
 * privilege_read_objects () - add the objects of a set
 *   return: error code
 *   set(in): NULL for none
 */
static int
privilege_read_objects (DB_COLLECTION *set, std::vector<OID> &objects)
{
  DB_VALUE value;
  int size = set == NULL ? 0 : set_size (set);

  for (int i = 0; i < size; i++)
    {
      int error_code = set_get_element_nocopy (set, i, &value);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      if (DB_VALUE_TYPE (&value) == DB_TYPE_OID)
	{
	  objects.push_back (*db_get_oid (&value));
	}
    }

  return NO_ERROR;
}

/*
 * privilege_read_disk_grants () - add the entries of a grants set from the disk image a row was read with. Building the
 *				   set takes most of the time of a check for a user that has thousands of grants
 *   return: error code
 *   is_read(out): false if the image is not laid out as a set of tagged elements with an offset table (or_get_set ())
 */
static int
privilege_read_disk_grants (char *disk_set, std::vector<privilege_grant> &grants, bool &is_read)
{
  OR_BUF buf;
  DB_TYPE set_type;
  char *offset_ptr;
  int size, has_domain, bound_bits, offset_table, element_tags, offset;
  int rc = NO_ERROR;

  is_read = false;
  or_init (&buf, disk_set, 0);
  rc = or_get_set_header (&buf, &set_type, &size, &has_domain, &bound_bits, &offset_table, &element_tags, NULL);
  if (rc != NO_ERROR)
    {
      return NO_ERROR;
    }
  if (size == 0)
    {
      /* an empty set has no offset table */
      is_read = true;
      return NO_ERROR;
    }
  if (!offset_table || !element_tags)
    {
      return NO_ERROR;
    }

  offset_ptr = buf.ptr;
  or_advance (&buf, OR_VAR_TABLE_SIZE (size));
  if (has_domain)
    {
      or_advance (&buf, or_get_int (&buf, &rc));
    }

  grants.reserve (grants.size () + size / GRANT_LENGTH);
  offset = OR_GET_OFFSET (offset_ptr);
  for (int i = 0; i + GRANT_LENGTH <= size; i += GRANT_LENGTH)
    {
      privilege_grant grant = { 0, OID_INITIALIZER, 0 };

      for (int j = 0; j < GRANT_LENGTH; j++)
	{
	  DB_VALUE value;
	  int next_offset, error_code;

	  offset_ptr += BIG_VAR_OFFSET_SIZE;
	  next_offset = OR_GET_OFFSET (offset_ptr);
	  error_code = or_get_value (&buf, &value, NULL, next_offset - offset, true);
	  if (error_code != NO_ERROR)
	    {
	      pr_clear_value (&value);
	      return error_code;
	    }
	  offset = next_offset;

	  if (j == GRANT_OBJECT && DB_VALUE_TYPE (&value) == DB_TYPE_OID)
	    {
	      grant.object = *db_get_oid (&value);
	    }
	  else if (j == GRANT_TYPE)
	    {
	      grant.type = db_get_int (&value);
	    }
	  else if (j == GRANT_BITS)
	    {
	      grant.bits = db_get_int (&value);
	    }
	  pr_clear_value (&value);
	}
      grants.push_back (grant);
    }

  is_read = true;
  return NO_ERROR;
}

/*
 * privilege_read_grants () - add the entries of a grants set
 *   return: error code
 *   set(in): NULL for none
 */
static int
privilege_read_grants (DB_COLLECTION *set, std::vector<privilege_grant> &grants)
{
  DB_VALUE object, type, bits;
  int size;

  if (set != NULL && set->disk_set != NULL)
    {
      bool is_read;
      int error_code = privilege_read_disk_grants (set->disk_set, grants, is_read);

      if (error_code != NO_ERROR || is_read)
	{
	  return error_code;
	}
    }

  size = set == NULL ? 0 : set_size (set);
  for (int i = 0; i + GRANT_LENGTH <= size; i += GRANT_LENGTH)
    {
      privilege_grant grant = { 0, OID_INITIALIZER, 0 };
      int error_code = set_get_element_nocopy (set, i + GRANT_OBJECT, &object);

      if (error_code == NO_ERROR)
	{
	  error_code = set_get_element_nocopy (set, i + GRANT_TYPE, &type);
	}
      if (error_code == NO_ERROR)
	{
	  error_code = set_get_element_nocopy (set, i + GRANT_BITS, &bits);
	}
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      if (DB_VALUE_TYPE (&object) == DB_TYPE_OID)
	{
	  grant.object = *db_get_oid (&object);
	}
      grant.type = db_get_int (&type);
      grant.bits = db_get_int (&bits);
      grants.push_back (grant);
    }

  return NO_ERROR;
}

/*
 * privilege_has_object () - whether an object is among objects
 */
static bool
privilege_has_object (const std::vector<OID> &objects, const OID &object)
{
  return std::any_of (objects.begin (), objects.end (), [&object] (const OID &oid)
  {
    return OID_EQ (&oid, &object);
  });
}

/*
 * privilege_are_grants_reduced () - whether a target has lost a bit
 */
static int
privilege_are_grants_reduced (DB_COLLECTION *old_set, DB_COLLECTION *new_set, bool &is_reduced)
{
  std::vector<privilege_grant> old_grants, new_grants;
  int error_code = privilege_read_grants (old_set, old_grants);

  is_reduced = false;
  if (error_code == NO_ERROR)
    {
      error_code = privilege_read_grants (new_set, new_grants);
    }
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  auto is_before = [] (const privilege_grant &a, const privilege_grant &b)
  {
    return a.type != b.type ? a.type < b.type : OID_LT (&a.object, &b.object);
  };
  std::sort (new_grants.begin (), new_grants.end (), is_before);
  is_reduced = std::any_of (old_grants.begin (), old_grants.end (), [&] (const privilege_grant &grant)
  {
    /* the grantors of a target have an entry each */
    auto range = std::equal_range (new_grants.begin (), new_grants.end (), grant, is_before);
    int bits = 0;

    for (auto it = range.first; it != range.second; ++it)
      {
	bits |= it->bits;
      }
    return !OID_ISNULL (&grant.object) && (grant.bits & ~bits) != 0;
  });
  return NO_ERROR;
}

/*
 * privilege_is_group_lost () - whether a user has left a group
 */
static int
privilege_is_group_lost (DB_COLLECTION *old_set, DB_COLLECTION *new_set, bool &is_lost)
{
  std::vector<OID> old_groups, new_groups;
  int error_code = privilege_read_objects (old_set, old_groups);

  is_lost = false;
  if (error_code == NO_ERROR)
    {
      error_code = privilege_read_objects (new_set, new_groups);
    }
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  is_lost = std::any_of (old_groups.begin (), old_groups.end (), [&new_groups] (const OID &group)
  {
    return !privilege_has_object (new_groups, group);
  });
  return NO_ERROR;
}

/*
 * privilege_find_catalog () - the attribute that gives the privileges of a catalog row: _db_authorization, _db_user,
 *			       _db_server, _db_stored_procedure, _db_package
 *   return: NULL when the rows of the class give no privileges
 */
static privilege_attribute *
privilege_find_catalog (const OID *class_oid)
{
  for (privilege_attribute *attr :
       {
	       &privilege_Grants_attr, &privilege_Groups_attr, &privilege_Server_owner_attr,
	       &privilege_Procedure_owner_attr, &privilege_Package_owner_attr
       })
    {
      if (oid_check_cached_class_oid (attr->class_id, class_oid))
	{
	  return attr;
	}
    }
  return NULL;
}

/*
 * privilege_is_catalog () - whether the rows of a class give privileges
 */
bool
privilege_is_catalog (const OID *class_oid)
{
  return privilege_find_catalog (class_oid) != NULL;
}

/*
 * privilege_note_reduction () - remember that the transaction took privileges away
 */
static void
privilege_note_reduction (THREAD_ENTRY *thread_p)
{
  LOG_FIND_CURRENT_TDES (thread_p)->privileges_reduced = true;
}

/*
 * privilege_note_update () - see whether the update of a catalog row takes privileges away
 *   return: error code, the caller fails the update
 *   class_oid(in):
 *   oid(in):
 *   old_recdes(in):
 *   new_recdes(in):
 */
int
privilege_note_update (THREAD_ENTRY *thread_p, const OID *class_oid, OID *oid, RECDES *old_recdes, RECDES *new_recdes)
{
  /* heap_update_logical () has marked the transaction if the row is a catalog's */
  if (!LOG_FIND_CURRENT_TDES (thread_p)->privileges_changed)
    {
      return NO_ERROR;
    }

  privilege_attribute_reader old_row (thread_p), new_row (thread_p);
  privilege_attribute *attr = privilege_find_catalog (class_oid);
  bool is_reduced = false;
  int error_code;

  if (attr == NULL)
    {
      return NO_ERROR;
    }

  error_code = old_row.read (class_oid, oid, old_recdes, *attr);
  if (error_code == NO_ERROR)
    {
      error_code = new_row.read (class_oid, oid, new_recdes, *attr);
    }
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  if (attr == &privilege_Grants_attr)
    {
      error_code = privilege_are_grants_reduced (old_row.get_set (), new_row.get_set (), is_reduced);
    }
  else if (attr == &privilege_Groups_attr)
    {
      error_code = privilege_is_group_lost (old_row.get_set (), new_row.get_set (), is_reduced);
    }
  else
    {
      const OID *old_owner = old_row.get_oid ();
      const OID *new_owner = new_row.get_oid ();
      is_reduced = old_owner != NULL && (new_owner == NULL || !OID_EQ (old_owner, new_owner));
    }

  if (error_code == NO_ERROR && is_reduced)
    {
      privilege_note_reduction (thread_p);
    }
  return error_code;
}

/*
 * privilege_note_delete () - see whether the delete of a row takes privileges away
 */
void
privilege_note_delete (THREAD_ENTRY *thread_p, const OID *class_oid)
{
  if (privilege_is_catalog (class_oid))
    {
      privilege_note_reduction (thread_p);
    }
}

/*
 * privilege_read_class_owner () - read the owner of a class or a view
 *   return: error code
 *   exists(out): false if there is no such class
 */
static int
privilege_read_class_owner (THREAD_ENTRY *thread_p, const OID *class_oid, bool &exists, OID &owner)
{
  HEAP_SCANCACHE scan;
  RECDES recdes = RECDES_INITIALIZER;
  SCAN_CODE scan_code;
  int error_code;

  exists = false;
  error_code = heap_scancache_quick_start_root_hfid (thread_p, &scan);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  scan_code = heap_get_class_record (thread_p, class_oid, &recdes, &scan, PEEK);
  if (scan_code == S_SUCCESS)
    {
      exists = true;
      or_class_owner (&recdes, &owner);
    }
  else if (scan_code == S_DOESNT_EXIST)
    {
      er_clear ();
    }
  else
    {
      ASSERT_ERROR_AND_SET (error_code);
    }
  (void) heap_scancache_end (thread_p, &scan);
  return error_code;
}

/*
 * privilege_note_class_update () - see whether the update of a class or a view changes its owner
 *   return: error code, the caller fails the update
 *   class_oid(in):
 *   new_recdes(in):
 */
int
privilege_note_class_update (THREAD_ENTRY *thread_p, const OID *class_oid, RECDES *new_recdes)
{
  OID old_owner, new_owner;
  bool exists;
  int error_code = privilege_read_class_owner (thread_p, class_oid, exists, old_owner);

  if (error_code == NO_ERROR && exists)
    {
      or_class_owner (new_recdes, &new_owner);
      if (!OID_EQ (&old_owner, &new_owner))
	{
	  LOG_FIND_CURRENT_TDES (thread_p)->privileges_changed = true;
	  privilege_note_reduction (thread_p);
	}
    }
  return error_code;
}

/*
 * privilege_get_reduction_number () - the reduction number now
 */
INT64
privilege_get_reduction_number ()
{
  return privilege_Reduction_number.load ();
}

/*
 * privilege_move_reduction_number_on_commit () - move the number once the commit is visible to new snapshots
 */
void
privilege_move_reduction_number_on_commit (LOG_TDES *tdes)
{
  if (tdes->privileges_reduced)
    {
      ++privilege_Reduction_number;
      tdes->privileges_reduced = false;
    }
}

/*
 * privilege_is_changed_by_me () - whether the transaction itself changed a privilege or a class of a list
 */
bool
privilege_is_changed_by_me (THREAD_ENTRY *thread_p, int n_privileges, const XASL_PRIVILEGE *privileges)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);

  return (tdes->privileges_changed
	  || std::any_of (privileges, privileges + n_privileges, [tdes] (const XASL_PRIVILEGE &privilege)
  {
    return (privilege.kind == XASL_PRIVILEGE_OBJECT && privilege.auth != DB_AUTH_EXECUTE
	    && tdes->m_modified_classes.has_class (privilege.object));
  }));
}

/*
 * privilege_lock_classes () - keep the owners of the classes and the views of a list
 *   return: error code
 */
int
privilege_lock_classes (THREAD_ENTRY *thread_p, int n_privileges, const XASL_PRIVILEGE *privileges)
{
  for (int i = 0; i < n_privileges; i++)
    {
      if (privileges[i].kind == XASL_PRIVILEGE_OBJECT && privileges[i].auth != DB_AUTH_EXECUTE
	  && lock_object (thread_p, &privileges[i].object, oid_Root_class_oid, SCH_S_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
	{
	  int error_code;

	  ASSERT_ERROR_AND_SET (error_code);
	  return error_code;
	}
    }
  return NO_ERROR;
}

/* the users that cannot be dropped */
static OID privilege_Dba = OID_INITIALIZER;
static OID privilege_Public = OID_INITIALIZER;

/*
 * privilege_initialize () - find the users DBA and PUBLIC when the server starts
 *   return: error code
 */
int
privilege_initialize (THREAD_ENTRY *thread_p)
{
  OID class_oid = *oid_get_cached_class_oid (OID_CACHE_USER_CLASS_ID);
  OID user_oid = OID_INITIALIZER;
  HFID hfid;
  HEAP_SCANCACHE scan;
  RECDES recdes = RECDES_INITIALIZER;
  MVCC_SNAPSHOT snapshot;
  bool holds_vacuum = false;
  SCAN_CODE scan_code;
  int error_code;

  error_code = privilege_find_attribute (thread_p, &class_oid, privilege_User_name_attr);
  if (error_code == NO_ERROR)
    {
      error_code = heap_get_class_hfid (thread_p, &class_oid, &hfid, NULL);
    }
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  /* no lock, which a prepared transaction that changed the row of a user may hold */
  error_code = heap_scancache_start (thread_p, &scan, &hfid, &class_oid, true,
				     logtb_get_catalog_read_snapshot (thread_p, &snapshot, &holds_vacuum));
  if (error_code == NO_ERROR)
    {
      do
	{
	  recdes.data = NULL;
	  scan_code = heap_next (thread_p, &hfid, &class_oid, &user_oid, &recdes, &scan, COPY,
				 HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  if (scan_code == S_SUCCESS)
	    {
	      privilege_attribute_reader reader (thread_p);

	      error_code = reader.read (&class_oid, &user_oid, &recdes, privilege_User_name_attr);
	      if (error_code == NO_ERROR && reader.get_string () != NULL)
		{
		  if (strcmp (reader.get_string (), "DBA") == 0)
		    {
		      privilege_Dba = user_oid;
		    }
		  else if (strcmp (reader.get_string (), "PUBLIC") == 0)
		    {
		      privilege_Public = user_oid;
		    }
		}
	    }
	  else if (scan_code != S_END)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	    }
	}
      while (scan_code == S_SUCCESS && error_code == NO_ERROR);
      (void) heap_scancache_end (thread_p, &scan);
    }
  if (holds_vacuum)
    {
      logtb_release_catalog_read_snapshot (thread_p, &snapshot);
    }
  if (error_code == NO_ERROR && (OID_ISNULL (&privilege_Dba) || OID_ISNULL (&privilege_Public)))
    {
      error_code = ER_AU_INVALID_USER;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, OID_ISNULL (&privilege_Dba) ? "DBA" : "PUBLIC");
    }
  return error_code;
}

/* what a user can do, of one snapshot */
struct privilege_user
{
  bool exists = false;
  std::vector<OID> groups;
  bool has_grants = false;		/* grants are read */
  std::vector<privilege_grant> grants;	/* of the user and of the groups */
  OID authorization;
};

/*
 * privilege_checker - checks lists against one snapshot
 */
class privilege_checker
{
  public:
    privilege_checker (THREAD_ENTRY *thread_p, MVCC_SNAPSHOT *snapshot)
      : m_thread_p (thread_p)
      , m_snapshot (snapshot)
    {
    }

    int check (int n_privileges, const XASL_PRIVILEGE *privileges, bool &has_privileges);
    int get_granted_bits (const OID &user_oid, int type, const OID &object, int &bits);

  private:
    int read_row (const OID &oid, privilege_attribute &attr, bool &exists, OID *value, std::vector<OID> *oids,
		  std::vector<privilege_grant> *grants);
    int read_user (const OID &oid, privilege_user &user);
    int read_grants (privilege_user &user);
    int add_granted_bits (privilege_user &user, int type, const OID &object, int &bits);

    THREAD_ENTRY *m_thread_p;
    MVCC_SNAPSHOT *m_snapshot;
};

/*
 * read_row () - read an attribute of a catalog row: an object, a set of objects or a grants set
 *   return: error code
 */
int
privilege_checker::read_row (const OID &oid, privilege_attribute &attr, bool &exists, OID *value,
			     std::vector<OID> *oids, std::vector<privilege_grant> *grants)
{
  OID class_oid = *oid_get_cached_class_oid (attr.class_id);
  OID row_oid = oid;
  HEAP_SCANCACHE scan;
  RECDES recdes = RECDES_INITIALIZER;
  SCAN_CODE scan_code;
  int error_code;

  exists = false;
  error_code = privilege_find_attribute (m_thread_p, &class_oid, attr);
  if (error_code == NO_ERROR)
    {
      error_code = heap_scancache_quick_start_with_class_oid (m_thread_p, &scan, &class_oid);
    }
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  scan.mvcc_snapshot = m_snapshot;

  scan_code = heap_get_visible_version (m_thread_p, &row_oid, &class_oid, &recdes, &scan, COPY, NULL_CHN,
					HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  if (scan_code == S_SUCCESS)
    {
      privilege_attribute_reader reader (m_thread_p);

      exists = true;
      error_code = reader.read (&class_oid, &row_oid, &recdes, attr);
      if (error_code == NO_ERROR && value != NULL)
	{
	  if (reader.get_oid () != NULL)
	    {
	      *value = *reader.get_oid ();
	    }
	  else
	    {
	      OID_SET_NULL (value);
	    }
	}
      if (error_code == NO_ERROR && oids != NULL)
	{
	  error_code = privilege_read_objects (reader.get_set (), *oids);
	}
      if (error_code == NO_ERROR && grants != NULL)
	{
	  error_code = privilege_read_grants (reader.get_set (), *grants);
	}
    }
  else if (scan_code == S_DOESNT_EXIST || scan_code == S_SNAPSHOT_NOT_SATISFIED)
    {
      er_clear ();
    }
  else
    {
      ASSERT_ERROR_AND_SET (error_code);
    }
  (void) heap_scancache_end (m_thread_p, &scan);

  return error_code;
}

int
privilege_checker::read_user (const OID &oid, privilege_user &user)
{
  int error_code;

  user.has_grants = false;
  user.groups.clear ();
  user.grants.clear ();
  error_code = read_row (oid, privilege_Groups_attr, user.exists, NULL, &user.groups, NULL);
  if (error_code == NO_ERROR && user.exists)
    {
      error_code = read_row (oid, privilege_Authorization_attr, user.exists, &user.authorization, NULL, NULL);
    }
  return error_code;
}

int
privilege_checker::read_grants (privilege_user &user)
{
  bool exists;
  int error_code;

  if (user.has_grants)
    {
      return NO_ERROR;
    }

  error_code = read_row (user.authorization, privilege_Grants_attr, exists, NULL, NULL, &user.grants);
  for (const OID &group : user.groups)
    {
      OID authorization;

      if (error_code == NO_ERROR)
	{
	  error_code = read_row (group, privilege_Authorization_attr, exists, &authorization, NULL, NULL);
	}
      if (error_code == NO_ERROR && exists)
	{
	  error_code = read_row (authorization, privilege_Grants_attr, exists, NULL, NULL, &user.grants);
	}
      if (error_code != NO_ERROR)
	{
	  break;
	}
    }
  user.has_grants = true;
  return error_code;
}

/*
 * add_granted_bits () - add the bits the grants to the user and to the groups give on an object
 */
int
privilege_checker::add_granted_bits (privilege_user &user, int type, const OID &object, int &bits)
{
  int error_code = read_grants (user);

  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  for (const privilege_grant &grant : user.grants)
    {
      if (grant.type == type && OID_EQ (&grant.object, &object))
	{
	  bits |= grant.bits;
	}
    }
  return NO_ERROR;
}

int
privilege_checker::get_granted_bits (const OID &user_oid, int type, const OID &object, int &bits)
{
  privilege_user user;
  int error_code = read_user (user_oid, user);

  bits = 0;
  if (error_code != NO_ERROR || !user.exists)
    {
      return error_code;
    }
  return add_granted_bits (user, type, object, bits);
}

/*
 * check () - decide each line as the client does (au_compute_privilege (), au_check_owner ())
 *   return: error code
 */
int
privilege_checker::check (int n_privileges, const XASL_PRIVILEGE *privileges, bool &has_privileges)
{
  privilege_user user;
  OID user_oid = OID_INITIALIZER, owner;
  int error_code;

  has_privileges = false;
  auto refuse = [this] (const XASL_PRIVILEGE &privilege, int auth)
  {
    m_thread_p->refused_object = privilege.object;
    m_thread_p->refused_kind = privilege.kind;
    m_thread_p->refused_auth = auth;
    return NO_ERROR;
  };
  for (int i = 0; i < n_privileges; i++)
    {
      const XASL_PRIVILEGE &privilege = privileges[i];
      const bool is_procedure = privilege.kind == XASL_PRIVILEGE_OBJECT && privilege.auth == DB_AUTH_EXECUTE;
      bool exists, is_dba;
      int type = DB_OBJECT_CLASS;
      int bits = 0;

      /* the list is sorted by the user */
      if (!OID_EQ (&user_oid, &privilege.user))
	{
	  user_oid = privilege.user;
	  error_code = read_user (user_oid, user);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	}
      if (!user.exists)
	{
	  return refuse (privilege, privilege.auth);
	}

      is_dba = OID_EQ (&user_oid, &privilege_Dba) || privilege_has_object (user.groups, privilege_Dba);

      if (privilege.kind == XASL_PRIVILEGE_DBA)
	{
	  if (!is_dba)
	    {
	      return refuse (privilege, privilege.auth);
	    }
	  continue;
	}

      if (privilege.kind == XASL_PRIVILEGE_SERVER)
	{
	  error_code = read_row (privilege.object, privilege_Server_owner_attr, exists, &owner, NULL, NULL);
	}
      else if (is_procedure)
	{
	  type = DB_OBJECT_PROCEDURE;
	  error_code = read_row (privilege.object, privilege_Procedure_owner_attr, exists, &owner, NULL, NULL);
	}
      else if (privilege.kind == XASL_PRIVILEGE_PACKAGE)
	{
	  type = DB_OBJECT_PACKAGE;
	  error_code = read_row (privilege.object, privilege_Package_owner_attr, exists, &owner, NULL, NULL);
	}
      else
	{
	  error_code = privilege_read_class_owner (m_thread_p, &privilege.object, exists, owner);
	}
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      if (!exists)
	{
	  if (privilege.kind == XASL_PRIVILEGE_SERVER)
	    {
	      /* DROP SERVER does not drop the plans, and nobody has lost a privilege */
	      continue;
	    }
	  return refuse (privilege, privilege.auth);
	}
      if (is_dba || OID_EQ (&owner, &user_oid) || privilege_has_object (user.groups, owner))
	{
	  continue;
	}
      if (privilege.kind == XASL_PRIVILEGE_SERVER)
	{
	  return refuse (privilege, privilege.auth);
	}
      if (OID_EQ (&owner, &privilege_Public))
	{
	  continue;
	}

      error_code = add_granted_bits (user, type, privilege.object, bits);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      if ((bits & privilege.auth) != privilege.auth)
	{
	  return refuse (privilege, privilege.auth & ~bits);
	}
    }

  has_privileges = true;
  return NO_ERROR;
}

/*
 * privilege_set_statement () - remember which statement of the client a request belongs to
 *   statement(in): 0 if the client runs none
 */
void
privilege_set_statement (THREAD_ENTRY *thread_p, INT64 statement)
{
  LOG_FIND_CURRENT_TDES (thread_p)->client_statement = statement;
}

static INT64
privilege_get_oid_key (const OID &oid)
{
  return ((INT64) oid.pageid << 32) | ((INT64) (unsigned short) oid.volid << 16) | (unsigned short) oid.slotid;
}

static passed_privileges::key
privilege_get_key (const XASL_PRIVILEGE &privilege)
{
  return { privilege_get_oid_key (privilege.user), privilege_get_oid_key (privilege.object), privilege.kind };
}

/*
 * privilege_get_passed () - what the statements at the level of the one that the request belongs to passed. A statement
 *			     inside another one leaves what the outer one passed as it is
 */
static passed_privileges &
privilege_get_passed (LOG_TDES *tdes)
{
  const size_t level = tdes->client_statement & QUERY_STATEMENT_LEVEL_MASK;

  if (tdes->passed.size () <= level)
    {
      tdes->passed.resize (level + 1);
    }
  return tdes->passed[level];
}

/*
 * privilege_renew_passed () - drop what the earlier statements passed before a reduction. What the statement that runs
 *			       passed holds until it ends
 */
static passed_privileges &
privilege_renew_passed (LOG_TDES *tdes)
{
  passed_privileges &passed = privilege_get_passed (tdes);
  const INT64 current = privilege_get_reduction_number ();

  if ((tdes->client_statement == 0 || passed.statement != tdes->client_statement)
      && (passed.number != current || passed.privileges.size () >= PASSED_PRIVILEGES_MAX))
    {
      passed.privileges.clear ();
      passed.number = current;
    }
  passed.statement = tdes->client_statement;
  return passed;
}

static bool
privilege_is_line_passed (const passed_privileges &passed, const XASL_PRIVILEGE &privilege)
{
  const auto it = passed.privileges.find (privilege_get_key (privilege));

  return it != passed.privileges.end () && (it->second & privilege.auth) == privilege.auth;
}

/*
 * privilege_get_passed_number () - tell whoever keeps that a privilege passed when to ask again: when the number differs
 *				    from the one it got with the answer, or is 0
 */
INT64
privilege_get_passed_number (THREAD_ENTRY *thread_p)
{
  const LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);

  return tdes == NULL || tdes->privileges_changed ? 0 : tdes->passed_number;
}

/*
 * privilege_is_passed () - whether the connection passed every line of a list before and it still holds: no privilege has
 *			    been reduced since, or the statement that runs is the same one
 *   return: true if it does not need to be decided again
 *   number(out): the reduction number it passed with, older than the current one if the statement is what keeps it
 *
 * Note: nothing that passed holds after the transaction itself changed a privilege.
 */
bool
privilege_is_passed (THREAD_ENTRY *thread_p, int n_privileges, const XASL_PRIVILEGE *privileges, INT64 *number)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  const passed_privileges &passed = privilege_renew_passed (tdes);

  *number = passed.number;
  return !tdes->privileges_changed
	 && std::all_of (privileges, privileges + n_privileges, [&passed] (const XASL_PRIVILEGE &privilege)
  {
    return privilege_is_line_passed (passed, privilege);
  });
}

/*
 * privilege_note_passed () - keep the lines of a list that another connection passed, for the rest of the statement
 *   return: false if a privilege has been reduced since, so that the list has to be decided
 *   number(in): the reduction number the list passed with
 */
bool
privilege_note_passed (THREAD_ENTRY *thread_p, int n_privileges, const XASL_PRIVILEGE *privileges, INT64 number)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  passed_privileges &passed = privilege_renew_passed (tdes);

  if (tdes->privileges_changed || passed.number > number)
    {
      return false;
    }
  for (int i = 0; i < n_privileges; i++)
    {
      passed.privileges[privilege_get_key (privileges[i])] |= privileges[i].auth;
    }
  return true;
}

/*
 * privilege_forget_rolled_back () - drop what passed on the classes that a rollback restores. The rollback of a creation
 *				     lets another class take the OID
 *   savept_lsa(in): NULL for the whole transaction
 */
void
privilege_forget_rolled_back (LOG_TDES *tdes, const LOG_LSA *savept_lsa)
{
  tdes->m_modified_classes.map ([tdes, savept_lsa] (const tx_transient_class_entry &entry, bool &)
  {
    /* equal if nothing was logged between the savepoint and the change */
    if (savept_lsa != NULL && LSA_LT (&entry.m_last_modified_lsa, savept_lsa))
      {
	return;
      }
    for (passed_privileges &passed : tdes->passed)
      {
	for (auto it = passed.privileges.begin (); it != passed.privileges.end ();)
	  {
	    it = it->first.object == privilege_get_oid_key (entry.m_class_oid) ? passed.privileges.erase (it) : std::next (it);
	  }
      }
  });
}

/*
 * privilege_count_procedure () - count a stored procedure of the transaction that starts or ends. While one runs, the
 *				  end of the transaction drops what the connection passed (logtb_clear_tdes ())
 */
void
privilege_count_procedure (THREAD_ENTRY *thread_p, bool is_start)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);

  if (tdes != NULL)
    {
      (void) ATOMIC_INC_32 (&tdes->running_procedures, is_start ? 1 : -1);
    }
}

/*
 * privilege_check () - whether the users have the privileges of a list now, whatever the isolation level
 *   return: error code
 *   has_privileges(out):
 *
 * Note: privilege_is_passed () comes first. It drops what the connection passed before a reduction. What it keeps is not
 *	 decided again.
 */
int
privilege_check (THREAD_ENTRY *thread_p, int n_privileges, const XASL_PRIVILEGE *privileges, bool *has_privileges)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  passed_privileges &passed = privilege_get_passed (tdes);
  std::vector<XASL_PRIVILEGE> lines;
  MVCC_SNAPSHOT snapshot;
  bool holds_vacuum = false;
  int error_code;

  for (int i = 0; i < n_privileges; i++)
    {
      if (tdes->privileges_changed || !privilege_is_line_passed (passed, privileges[i]))
	{
	  lines.push_back (privileges[i]);
	}
    }

  privilege_checker checker (thread_p, logtb_get_catalog_read_snapshot (thread_p, &snapshot, &holds_vacuum));
  error_code = checker.check ((int) lines.size (), lines.data (), *has_privileges);
  if (holds_vacuum)
    {
      logtb_release_catalog_read_snapshot (thread_p, &snapshot);
    }

  if (error_code == NO_ERROR && *has_privileges && !tdes->privileges_changed)
    {
      for (const XASL_PRIVILEGE &line : lines)
	{
	  passed.privileges[privilege_get_key (line)] |= line.auth;
	}
    }
  return error_code;
}

/*
 * privilege_get_granted () - the bits granted to a user and its groups on an object now, whatever the isolation level
 *   return: error code
 *   type(in): DB_OBJECT_TYPE
 *   object(in): NULL OID for a system object
 *   bits(out):
 */
int
privilege_get_granted (THREAD_ENTRY *thread_p, const OID *user, int type, const OID *object, int *bits)
{
  MVCC_SNAPSHOT snapshot;
  bool holds_vacuum = false;
  int error_code;

  privilege_checker checker (thread_p, logtb_get_catalog_read_snapshot (thread_p, &snapshot, &holds_vacuum));
  error_code = checker.get_granted_bits (*user, type, *object, *bits);
  if (holds_vacuum)
    {
      logtb_release_catalog_read_snapshot (thread_p, &snapshot);
    }
  return error_code;
}

/*
 * privilege_check_list () - decide the list of a statement that runs without a plan of the XASL cache
 *   return: error code, ER_QPROC_INVALID_XASLNODE if the users do not have the privileges
 *   is_kept(out): whether it holds until the statement ends, false after the transaction changed something
 */
int
privilege_check_list (THREAD_ENTRY *thread_p, int n_privileges, const XASL_PRIVILEGE *privileges, bool *is_kept)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  INT64 number;

  *is_kept = false;
  if (!privilege_is_passed (thread_p, n_privileges, privileges, &number))
    {
      bool has_privileges = false;
      int error_code = privilege_lock_classes (thread_p, n_privileges, privileges);

      if (error_code == NO_ERROR)
	{
	  error_code = privilege_check (thread_p, n_privileges, privileges, &has_privileges);
	}
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      if (!has_privileges)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	  return ER_QPROC_INVALID_XASLNODE;
	}
    }

  *is_kept = !tdes->privileges_changed;
  return NO_ERROR;
}

/*
 * privilege_pack_refused () - pack the privilege the request was refused for into its reply
 *   return: the end of what was packed, OR_REFUSED_PRIVILEGE_SIZE bytes
 */
char *
privilege_pack_refused (THREAD_ENTRY *thread_p, char *ptr)
{
  ptr = or_pack_int (ptr, thread_p->refused_kind);
  ptr = or_pack_int (ptr, thread_p->refused_auth);
  ptr = or_pack_oid (ptr, &thread_p->refused_object);
  return ptr;
}
