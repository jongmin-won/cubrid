/*
 * Copyright 2008 Search Solution Corporation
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


/*
 * privilege_cl.c - the privileges a statement is compiled with: the list a compilation makes, the requests that have the
 *                  server judge it and what a refusal becomes
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>
#include <string.h>

#include "authenticate.h"
#include "authenticate_grant.hpp"
#include "db.h"
#include "dbi.h"
#include "error_manager.h"
#include "execute_statement.h"
#include "jsp_cl.h"
#include "locator_cl.h"
#include "network_interface_cl.h"
#include "object_accessor.h"
#include "parser.h"
#include "parser_message.h"
#include "query_cl.h"
#include "schema_manager.h"
#include "schema_system_catalog_constants.h"
#include "semantic_check.h"
#include "sp_context_rules.hpp"
#include "transaction_cl.h"
#include "trigger_manager.h"
#include "view_transform.h"
#include "work_space.h"
#include "xasl.h"
#include "xasl_regu_alloc.hpp"
#include "dbtype.h"

#include <string>
#include <vector>

/*
 * pt_is_checked_by_client () - whether the client checks the privileges of a statement by itself, when it compiles and
 *				when it executes it, each time after query_refresh_privileges ()
 */
bool
pt_is_checked_by_client (const PT_NODE * node)
{
  switch (node->node_type)
    {
    case PT_UPDATE_STATS:
    case PT_GET_STATS:
    case PT_SET_SYS_PARAMS:
    case PT_EXECUTE_TRIGGER:
    case PT_REMOVE_TRIGGER:
      return true;
    default:
      return pt_is_ddl_node_type (node->node_type);
    }
}

/*
 * pt_new_privilege_list () - make an empty list of the privileges a statement is compiled with
 *   return: the list, NULL with an error in the parser
 *   parser(in):
 *   is_collected(in): false if only the stored procedures and the DBLink servers are listed
 */
PT_PRIVILEGE_LIST *
pt_new_privilege_list (PARSER_CONTEXT * parser, bool is_collected)
{
  PT_PRIVILEGE_LIST *list = parser->free_privilege_lists;

  if (list != NULL)
    {
      parser->free_privilege_lists = list->next;
    }
  else
    {
      list = (PT_PRIVILEGE_LIST *) parser_alloc (parser, sizeof (PT_PRIVILEGE_LIST));
    }
  if (list == NULL)
    {
      PT_INTERNAL_ERROR (parser, "parser_alloc");
      return NULL;
    }
  list->next = NULL;
  list->first = NULL;
  list->synonyms = NULL;
  list->is_collected = is_collected;
  list->compiled_by = Au_user;
  list->passed_in = 0;
  list->has_refused_value = false;

  return list;
}

/*
 * pt_copy_privilege_list () - copy a list. The one who copies gives the copy back with pt_free_privilege_list ()
 *   return: the copy, NULL with an error in the parser
 *   parser(in):
 *   list(in): NULL for a statement whose privileges are not collected
 */
PT_PRIVILEGE_LIST *
pt_copy_privilege_list (PARSER_CONTEXT * parser, const PT_PRIVILEGE_LIST * list)
{
  PT_PRIVILEGE_LIST *copy = pt_new_privilege_list (parser, list != NULL && list->is_collected);

  if (copy != NULL && list != NULL)
    {
      for (const PT_PRIVILEGE * privilege = list->first; privilege != NULL; privilege = privilege->next)
	{
	  pt_add_privilege (parser, copy, privilege->user, privilege->kind, privilege->object, privilege->auth);
	}
      /* a synonym is only added before the others, so both lists can go on from the same ones */
      copy->synonyms = list->synonyms;
      copy->has_refused_value = list->has_refused_value;
    }

  return copy;
}

/*
 * pt_free_privilege_list () - give a copy back to its parser for the next one
 *   return: none
 *   parser(in): the one it was copied with
 *   list(in): nothing refers to it any more. NULL is allowed
 */
void
pt_free_privilege_list (PARSER_CONTEXT * parser, PT_PRIVILEGE_LIST * list)
{
  PT_PRIVILEGE **link;

  if (list == NULL)
    {
      return;
    }
  for (link = &list->first; *link != NULL; link = &(*link)->next)
    {
      ;
    }
  *link = parser->free_privileges;
  parser->free_privileges = list->first;
  list->first = NULL;

  list->next = parser->free_privilege_lists;
  parser->free_privilege_lists = list;
}

/*
 * pt_compare_privilege () - the order of a list
 *   return: negative, 0 or positive
 */
static int
pt_compare_privilege (const PT_PRIVILEGE * privilege, DB_OBJECT * user, PT_PRIVILEGE_KIND kind, DB_OBJECT * object)
{
  int cmp = oid_compare (WS_OID (privilege->user), WS_OID (user));

  if (cmp == 0)
    {
      cmp = (int) privilege->kind - (int) kind;
    }
  if (cmp == 0 && object != NULL)
    {
      cmp = oid_compare (WS_OID (privilege->object), WS_OID (object));
    }

  return cmp;
}

/*
 * pt_add_privilege () - add a line to a list, or its authorization to the line of the same user and object
 *   return: none
 */
void
pt_add_privilege (PARSER_CONTEXT * parser, PT_PRIVILEGE_LIST * list, DB_OBJECT * user, PT_PRIVILEGE_KIND kind,
		  DB_OBJECT * object, DB_AUTH auth)
{
  PT_PRIVILEGE **link;
  PT_PRIVILEGE *privilege;
  int cmp = -1;

  if (list == NULL)
    {
      assert (pt_has_error (parser));
      return;
    }

  for (link = &list->first; *link != NULL; link = &(*link)->next)
    {
      cmp = pt_compare_privilege (*link, user, kind, object);
      if (cmp >= 0)
	{
	  break;
	}
    }

  if (*link != NULL && cmp == 0)
    {
      if (((*link)->auth | auth) != (*link)->auth)
	{
	  (*link)->auth = (DB_AUTH) ((*link)->auth | auth);
	  list->passed_in = 0;
	}
      return;
    }

  privilege = parser->free_privileges;
  if (privilege != NULL)
    {
      parser->free_privileges = privilege->next;
    }
  else
    {
      privilege = (PT_PRIVILEGE *) parser_alloc (parser, sizeof (PT_PRIVILEGE));
    }
  if (privilege == NULL)
    {
      PT_INTERNAL_ERROR (parser, "parser_alloc");
      return;
    }
  privilege->user = user;
  privilege->kind = kind;
  privilege->object = object;
  privilege->auth = auth;
  privilege->name = NULL;
  privilege->chn = NULL_CHN;
  privilege->schema_undo_epoch = 0;
  privilege->next = *link;
  *link = privilege;
  list->passed_in = 0;
}

/*
 * pt_add_privileges () - add every line of a list to another one
 *   return: none
 *   parser(in): the parser of list
 *   list(in/out):
 *   from(in):
 *   auth(in): added to the authorization of each line
 */
void
pt_add_privileges (PARSER_CONTEXT * parser, PT_PRIVILEGE_LIST * list, const PT_PRIVILEGE_LIST * from, DB_AUTH auth)
{
  const PT_PRIVILEGE *privilege;

  if (list == NULL || from == NULL)
    {
      return;
    }

  for (privilege = from->first; privilege != NULL; privilege = privilege->next)
    {
      pt_add_privilege (parser, list, privilege->user, privilege->kind, privilege->object,
			(DB_AUTH) (privilege->auth | auth));
    }
  for (const PT_USED_SYNONYM * synonym = from->synonyms; synonym != NULL; synonym = synonym->next)
    {
      pt_note_synonym (parser, list, synonym->name, synonym->target);
    }
  list->has_refused_value = list->has_refused_value || from->has_refused_value;
}

/*
 * pt_note_synonym () - add a synonym the statement goes through, and the class it stands for, to a list
 *   return: none
 *   name(in): with its owner
 */
void
pt_note_synonym (PARSER_CONTEXT * parser, PT_PRIVILEGE_LIST * list, const char *name, DB_OBJECT * target)
{
  PT_USED_SYNONYM *synonym;

  for (synonym = list->synonyms; synonym != NULL; synonym = synonym->next)
    {
      if (synonym->target == target && strcmp (synonym->name, name) == 0)
	{
	  return;
	}
    }

  synonym = (PT_USED_SYNONYM *) parser_alloc (parser, sizeof (PT_USED_SYNONYM));
  if (synonym == NULL)
    {
      PT_INTERNAL_ERROR (parser, "parser_alloc");
      return;
    }
  synonym->name = pt_append_string (parser, NULL, name);
  synonym->target = target;
  synonym->schema_undo_epoch = tran_get_schema_undo_epoch ();
  synonym->next = list->synonyms;
  list->synonyms = synonym;
}

/*
 * pt_has_class_privilege () - whether a list names a class
 */
bool
pt_has_class_privilege (const PT_PRIVILEGE_LIST * list, DB_OBJECT * class_)
{
  for (const PT_PRIVILEGE * privilege = list->first; privilege != NULL; privilege = privilege->next)
    {
      if (privilege->kind == PT_PRIVILEGE_OBJECT && ws_is_same_object (privilege->object, class_))
	{
	  return true;
	}
    }
  return false;
}

/*
 * pt_is_collecting_privileges () - whether a check that passes now is one the statement or the view needs
 *   return: true if it is
 *   parser(in):
 */
bool
pt_is_collecting_privileges (const PARSER_CONTEXT * parser)
{
  return (parser->privileges != NULL && parser->privileges->is_collected
	  && (!Au_disable || parser->view_cache != NULL));
}

/*
 * pt_note_privilege () - add a check that passed to the list of the current compilation
 *   return: none
 */
void
pt_note_privilege (PARSER_CONTEXT * parser, PT_PRIVILEGE_KIND kind, DB_OBJECT * object, DB_AUTH auth)
{
  /* stored procedures and servers are checked even when the authorization is off */
  if (pt_is_collecting_privileges (parser)
      || (parser->privileges != NULL && (kind == PT_PRIVILEGE_SERVER || auth == DB_AUTH_EXECUTE)))
    {
      pt_add_privilege (parser, parser->privileges, Au_user, kind, object, auth);
    }
}

/*
 * pt_privilege_to_xasl () - a line as the server reads it
 *   return: none
 */
void
pt_privilege_to_xasl (const PT_PRIVILEGE * privilege, XASL_PRIVILEGE * line)
{
  static_assert ((int) PT_PRIVILEGE_OBJECT == (int) XASL_PRIVILEGE_OBJECT
		 && (int) PT_PRIVILEGE_SERVER == (int) XASL_PRIVILEGE_SERVER
		 && (int) PT_PRIVILEGE_DBA == (int) XASL_PRIVILEGE_DBA
		 && (int) PT_PRIVILEGE_PACKAGE == (int) XASL_PRIVILEGE_PACKAGE, "the privilege kinds differ");

  line->user = *WS_OID (privilege->user);
  line->kind = (int) privilege->kind;
  line->auth = (int) privilege->auth;
  if (privilege->object != NULL)
    {
      line->object = *WS_OID (privilege->object);
    }
  else
    {
      OID_SET_NULL (&line->object);
    }
}

/*
 * pt_begin_plan_privileges () - start the list of a plan with that of the statement. What the generation of the plan
 *                               adds is the plan's only.
 *   return: the list of the statement, to give to pt_end_plan_privileges ()
 */
PT_PRIVILEGE_LIST *
pt_begin_plan_privileges (PARSER_CONTEXT * parser)
{
  PT_PRIVILEGE_LIST *statement_privileges = parser->privileges;

  parser->privileges = pt_copy_privilege_list (parser, statement_privileges);

  return statement_privileges;
}

/*
 * pt_has_privileges () - whether a list holds every line of another one
 *   return: true or false
 *   list(in):
 *   lines(in):
 */
static bool
pt_has_privileges (const PT_PRIVILEGE_LIST * list, const PT_PRIVILEGE_LIST * lines)
{
  const PT_PRIVILEGE *held = list->first;

  for (const PT_PRIVILEGE * line = lines->first; line != NULL; line = line->next)
    {
      while (held != NULL && pt_compare_privilege (held, line->user, line->kind, line->object) < 0)
	{
	  held = held->next;
	}
      if (held == NULL || pt_compare_privilege (held, line->user, line->kind, line->object) != 0
	  || (held->auth | line->auth) != held->auth)
	{
	  return false;
	}
    }
  return true;
}

/*
 * pt_is_action_checked () - whether the running trigger action passed all of the current list when it started
 *   return: true or false
 */
bool
pt_is_action_checked (PARSER_CONTEXT * parser)
{
  return (parser->checked_privileges != NULL && parser->privileges != NULL
	  && pt_has_privileges (parser->checked_privileges, parser->privileges));
}

/*
 * pt_end_plan_privileges () - write the list of the plan to its header, and go back to that of the statement
 *   return: none
 *   xasl(in/out): NULL if the generation failed
 *   is_run_once(in): the running execution sends the plan and no cache keeps it
 *
 * Note: a trigger action is decided once, when it starts (pt_exec_trigger_stmt ()).
 */
void
pt_end_plan_privileges (PARSER_CONTEXT * parser, PT_PRIVILEGE_LIST * statement_privileges, XASL_NODE * xasl,
			bool is_run_once)
{
  const bool is_sent = (xasl != NULL && parser->privileges != NULL && !(is_run_once && pt_is_action_checked (parser)));
  const PT_PRIVILEGE *privilege;
  int count = 0;

  for (privilege = is_sent ? parser->privileges->first : NULL; privilege != NULL; privilege = privilege->next)
    {
      count++;
    }
  if (count > 0)
    {
      regu_array_alloc (&xasl->privileges, count);
      if (xasl->privileges == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "regu_array_alloc");
	  count = 0;
	}
      xasl->n_privileges = count;
      for (privilege = parser->privileges->first, count = 0; count < xasl->n_privileges; privilege = privilege->next)
	{
	  XASL_PRIVILEGE *line = &xasl->privileges[count++];

	  pt_privilege_to_xasl (privilege, line);
	  assert (!OID_ISTEMP (&line->user) && !OID_ISTEMP (&line->object));
	}
    }

  pt_free_privilege_list (parser, parser->privileges);
  parser->privileges = statement_privileges;
}

/* the catalogs whose rows give privileges */
static const char *const privilege_Catalogs[] = { CT_USER_NAME, CT_AUTHORIZATION_NAME, CT_SERVER_NAME,
  CT_STORED_PROC_NAME
};

/*
 * query_flush_privileges () - send the privileges the transaction changed to the server, which judges those of a plan
 *   return: error code
 */
int
query_flush_privileges (void)
{
  int isvirt;

  if (!ws_need_flush ())
    {
      return NO_ERROR;
    }

  for (size_t i = 0; i < sizeof (privilege_Catalogs) / sizeof (privilege_Catalogs[0]); i++)
    {
      MOP class_mop = ws_find_class (privilege_Catalogs[i]);

      if (class_mop != NULL && ws_has_dirty_objects (class_mop, &isvirt)
	  && locator_flush_all_instances (class_mop, DONT_DECACHE) != NO_ERROR)
	{
	  int error;

	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
    }
  return NO_ERROR;
}

/*
 * query_get_granted_privileges () - the privileges granted to the current user and its groups on an object now
 *   return: error code
 *   object(in): NULL for a system object
 *   bits(out):
 */
int
query_get_granted_privileges (DB_OBJECT_TYPE type, MOP object, unsigned int *bits)
{
  OID null_oid = OID_INITIALIZER;
  int error = query_flush_privileges ();

  if (error != NO_ERROR)
    {
      return error;
    }
  return qmgr_get_granted_privileges (WS_OID (Au_user), (int) type, object != NULL ? WS_OID (object) : &null_oid, bits);
}

/* the execution that runs, for the lists that passed in it (PT_PRIVILEGE_LIST), and the last number given to one */
static CUB_THREAD_LOCAL INT64 query_Execution = 0;
static CUB_THREAD_LOCAL INT64 query_Last_execution = 0;

/* the statements that run, one inside another. A trigger and static SQL belong to the one around them. The others start
 * one of their own, a level deeper */
static CUB_THREAD_LOCAL int query_Statement_depth = 0;
static CUB_THREAD_LOCAL int query_Statement_level = -1;
static CUB_THREAD_LOCAL INT64 query_Current_statement = 0;
static CUB_THREAD_LOCAL INT64 query_Last_statement = 0;

INT64
query_get_statement ()
{
  if (query_Statement_depth == 0)
    {
      return 0;
    }
  assert (0 <= query_Statement_level && query_Statement_level <= QUERY_STATEMENT_LEVEL_MASK);
  return (query_Current_statement << QUERY_STATEMENT_LEVEL_BITS) | query_Statement_level;
}

query_statement_number::query_statement_number (bool is_call, bool is_new)
{
  m_is_new = is_new || query_Statement_depth == 0;
  m_outer_statement = query_Current_statement;
  if (m_is_new)
    {
      query_Current_statement = ++query_Last_statement;
      query_Statement_level++;
    }
  query_Statement_depth++;
  m_outer_execution = query_Execution;
  query_Execution = is_call ? 0 : ++query_Last_execution;
}

query_statement_number::~query_statement_number ()
{
  query_Statement_depth--;
  if (m_is_new)
    {
      query_Current_statement = m_outer_statement;
      query_Statement_level--;
    }
  query_Execution = m_outer_execution;
}

/*
 * query_is_list_passed () - whether a list needs no request: it is empty, or it passed in the execution that runs
 */
bool
query_is_list_passed (const PT_PRIVILEGE_LIST * list)
{
  return list == NULL || list->first == NULL || (query_Execution != 0 && list->passed_in == query_Execution);
}

/*
 * query_check_privileges () - have the server decide a list that no plan carries
 *   return: error code, ER_QPROC_INVALID_XASLNODE if it refuses
 *   list(in/out): NULL or empty for nothing to decide
 */
int
query_check_privileges (PT_PRIVILEGE_LIST * list)
{
  std::vector < XASL_PRIVILEGE > lines;
  bool is_kept;
  int error;

  if (query_is_list_passed (list))
    {
      return NO_ERROR;
    }

  error = query_flush_privileges ();
  if (error != NO_ERROR)
    {
      return error;
    }
  for (const PT_PRIVILEGE * privilege = list->first; privilege != NULL; privilege = privilege->next)
    {
      lines.emplace_back ();
      pt_privilege_to_xasl (privilege, &lines.back ());
    }
  error = qmgr_check_privileges ((int) lines.size (), lines.data (), &is_kept);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (is_kept)
    {
      list->passed_in = query_Execution;
    }
  else if (query_Execution != 0)
    {
      /* the transaction changed something, so the lists that passed before are decided again */
      query_Execution = ++query_Last_execution;
    }
  return NO_ERROR;
}

/*
 * query_is_passed () - whether the statement that runs passed privileges of the current user on an object, although they
 *			are missing now
 *   return: error code
 *   object(in):
 *   auth(in): privilege bits
 *   is_passed(out):
 */
int
query_is_passed (DB_OBJECT_TYPE type, MOP object, unsigned int auth, bool * is_passed)
{
  *is_passed = false;
#if defined (CS_MODE)
  if (query_get_statement () != 0 && object != NULL && Au_user != NULL)
    {
      PT_PRIVILEGE privilege;
      XASL_PRIVILEGE line;
      bool is_kept;
      int error;

      privilege.user = Au_user;
      privilege.object = object;
      privilege.kind = type == DB_OBJECT_PACKAGE ? PT_PRIVILEGE_PACKAGE : PT_PRIVILEGE_OBJECT;
      privilege.auth = (DB_AUTH) auth;
      pt_privilege_to_xasl (&privilege, &line);

      er_stack_push ();
      error = qmgr_check_privileges (1, &line, &is_kept);
      if (error != NO_ERROR && !query_is_refused (error))
	{
	  er_stack_pop_and_keep_error ();
	  return error;
	}
      er_stack_pop ();
      qmgr_clear_refused_privilege ();
      *is_passed = error == NO_ERROR;
    }
#endif /* CS_MODE */
  /* in SA_MODE nobody else revokes while a statement runs */
  return NO_ERROR;
}

/*
 * query_is_refused () - whether the error is the server's refusal of the privileges of the last execution, not a plan
 *			 that is gone
 */
bool
query_is_refused (int error)
{
  XASL_PRIVILEGE privilege;

  return error == ER_QPROC_INVALID_XASLNODE && qmgr_get_refused_privilege (&privilege);
}

/*
 * query_set_refused_error () - end a refused execution that is not prepared again
 *   return: the authorization error, which is set, or error as it is if the server did not refuse
 *   error(in):
 */
int
query_set_refused_error (int error)
{
  XASL_PRIVILEGE privilege;

  if (!query_is_refused (error))
    {
      return error;
    }
  (void) qmgr_get_refused_privilege (&privilege);
  qmgr_clear_refused_privilege ();

  if (privilege.kind == XASL_PRIVILEGE_SERVER)
    {
      MOP server = ws_mop (&privilege.object, NULL);
      DB_VALUE name;
      int save;

      db_make_null (&name);
      AU_SAVE_AND_DISABLE (save);
      if (server == NULL || db_get (server, "link_name", &name) != NO_ERROR)
	{
	  db_make_null (&name);
	}
      AU_RESTORE (save);
      error = ER_DBLINK_SERVER_NOT_FOUND;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, DB_IS_NULL (&name) ? "" : db_get_string (&name));
      db_value_clear (&name);
    }
  else if (privilege.kind == XASL_PRIVILEGE_DBA)
    {
      error = ER_AU_DBA_ONLY;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, "");
    }
  else
    {
      assert (privilege.auth != DB_AUTH_NONE);
      error = appropriate_error (0, privilege.auth);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
    }
  return error;
}

/*
 * query_discard_privileges () - forget what this client computed from the privileges and the rows it computes them from
 *
 * Note: a statement that runs inside another one keeps the snapshot, and the schema version that the row being
 *	 written compares (obt_quit_edit ()).
 */
void
query_discard_privileges (void)
{
  if (sp_In_trigger_depth == 0 && sp_In_sql_depth == 0)
    {
      db_invalidate_mvcc_snapshot_before_statement ();
      sm_bump_local_schema_version ();
    }
  Au_cache.reset_authorization_caches ();
  Au_cache.reset_user_cache ();
  au_decache_users ();
}

/*
 * query_refresh_privileges () - before the client checks the privileges of a statement, let it see the ones committed
 *				 until now
 *   return: error code
 */
int
query_refresh_privileges (void)
{
  /* the epoch of the last call, kept across transactions */
  static CUB_THREAD_LOCAL INT64 seen_epoch = 0;
  const bool is_nested = sp_In_trigger_depth > 0 || sp_In_sql_depth > 0;
  INT64 epoch;
  int error;

  if (!is_nested)
    {
      db_invalidate_mvcc_snapshot_before_statement ();
    }
  error = tran_get_auth_epoch (&epoch);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (epoch != seen_epoch)
    {
      query_discard_privileges ();
      if (!is_nested)
	{
	  seen_epoch = epoch;
	}
    }
  return NO_ERROR;
}

/*
 * query_make_execute_privilege () - the line that a call of a stored procedure sends to the server with it
 *   return: error code
 */
int
query_make_execute_privilege (MOP procedure, XASL_PRIVILEGE * privilege)
{
  PT_PRIVILEGE_KIND kind;
  MOP object;
  int error = query_flush_privileges ();

  if (error == NO_ERROR)
    {
      error = jsp_get_execute_object (procedure, &kind, &object);
    }
  if (error == NO_ERROR)
    {
      privilege->user = *WS_OID (Au_user);
      privilege->object = *WS_OID (object);
      privilege->kind = kind;
      privilege->auth = DB_AUTH_EXECUTE;
    }
  return error;
}

/*
 * query_check_execute_privilege () - have the server decide the EXECUTE of a stored procedure that no statement calls
 *   return: error code
 */
int
query_check_execute_privilege (MOP procedure)
{
  XASL_PRIVILEGE privilege;
  bool is_kept;
  int error = query_make_execute_privilege (procedure, &privilege);

  if (error == NO_ERROR)
    {
      error = query_set_refused_error (qmgr_check_privileges (1, &privilege, &is_kept));
    }
  return error;
}

/*
 * query_check_object_privileges () - have the server decide a request on an object that no statement carries
 *   return: error code
 *   object(in): a row of a class or a view
 *   auth(in): what the request asks of the class
 *   n_names(in):
 *   names(in): the columns it reads or writes. The rows a path goes through have to be readable
 */
int
query_check_object_privileges (DB_OBJECT * object, DB_AUTH auth, int n_names, const char *const *names)
{
  PARSER_CONTEXT *parser;
  DB_OBJECT *class_object;
  unsigned int abort_count = tran_get_client_abort_count ();
  int error, save;

  if (Au_disable)
    {
      return NO_ERROR;
    }

  parser = parser_create_parser ();
  if (parser == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }
  parser->privileges = pt_new_privilege_list (parser, true);

  class_object = db_get_class (object);
  if (class_object != NULL)
    {
      if (auth & DB_AUTH_UPDATE)
	{
	  for (int i = 0; i < n_names; i++)
	    {
	      DB_ATTRIBUTE *attribute = db_get_attribute_force (class_object, names[i]);

	      if (attribute != NULL && db_attribute_is_shared (attribute))
		{
		  auth = (DB_AUTH) (auth | DB_AUTH_ALTER);
		}
	    }
	}
      mq_note_row_privileges (parser, class_object, auth, (auth & DB_AUTH_UPDATE) ? n_names : 0, names);
    }
  for (int i = 0; i < n_names; i++)
    {
      for (const char *dot = strchr (names[i], '.'); dot != NULL; dot = strchr (dot + 1, '.'))
	{
	  std::string path (names[i], dot - names[i]);
	  DB_VALUE value;

	  db_make_null (&value);
	  AU_SAVE_AND_DISABLE (save);
	  if (db_get (object, path.c_str (), &value) != NO_ERROR)
	    {
	      /* the request meets the same error */
	      db_make_null (&value);
	    }
	  AU_RESTORE (save);
	  if (DB_VALUE_TYPE (&value) == DB_TYPE_OBJECT && db_get_object (&value) != NULL
	      && (class_object = db_get_class (db_get_object (&value))) != NULL)
	    {
	      mq_note_row_privileges (parser, class_object, DB_AUTH_SELECT, 0, NULL);
	    }
	  db_value_clear (&value);
	}
    }
  error = tran_check_client_abort_since (abort_count);
  if (error != NO_ERROR)
    {
      parser_free_parser (parser);
      return error;
    }
  if (pt_has_error (parser))
    {
      pt_report_to_ersys (parser, PT_EXECUTION);
      ASSERT_ERROR_AND_SET (error);
      parser_free_parser (parser);
      return error;
    }
  er_clear ();

  error = query_check_privileges (parser->privileges);
  parser_free_parser (parser);
  if (query_is_refused (error))
    {
      query_discard_privileges ();
      error = query_set_refused_error (error);
    }
  return error;
}

/*
 * do_note_procedure () - add the EXECUTE of the stored procedures that a statement calls to its list, which the
 *			  generation of its plans would add only to the plans
 *   return: node
 */
static PT_NODE *
do_note_procedure (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int error;
  MOP procedure = NULL;

  if (node->node_type != PT_METHOD_CALL || PT_IS_METHOD (node))
    {
      return node;
    }

  error = jsp_check_call_privilege (parser, node, &procedure);
  if (error == NO_ERROR)
    {
      error = jsp_note_execute_privilege (parser, procedure);
    }
  if (error == NO_ERROR)
    {
      return node;
    }
  if (error == ER_SP_NOT_EXIST || error == ER_AU_EXECUTE_FAILURE)
    {
      /* reported when the call is reached, which a value that is not evaluated never is */
      er_clear ();
    }
  else
    {
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/*
 * do_check_unsent_privileges () - have the server decide the list of a statement before its plan is sent: its own triggers
 *				   run first, or no plan is sent as the query is false at compile time
 *   return: error code, ER_QPROC_INVALID_XASLNODE if it refuses
 */
int
do_check_unsent_privileges (PARSER_CONTEXT * parser)
{
  return pt_is_action_checked (parser) ? NO_ERROR : query_check_privileges (parser->privileges);
}

/*
 * do_note_procedures () - add the EXECUTE of the stored procedures that a statement calls to its list
 *   return: error code
 */
static int
do_note_procedures (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  er_clear ();
  (void) parser_walk_tree (parser, statement, do_note_procedure, NULL, NULL, NULL);
  return er_errid ();
}

/*
 * do_note_evaluated_query () - add what a query of an expression that the client evaluates needs to the list
 *   return: node
 */
static PT_NODE *
do_note_evaluated_query (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (PT_IS_QUERY_NODE_TYPE (node->node_type) || node->node_type == PT_INSERT)
    {
      PT_NODE *query = pt_translate_query_to_evaluate (parser, parser_copy_tree (parser, node));

      if (query != NULL)
	{
	  (void) do_note_procedures (parser, query);
	  parser_free_tree (parser, query);
	}
      if (query == NULL || pt_has_error (parser))
	{
	  /* reported when the query is reached, which one that is not evaluated never is */
	  pt_reset_error (parser);
	}
      er_clear ();
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  *continue_walk = PT_CONTINUE_WALK;
  if (!parser->flag.is_evaluating_trigger_expression && node->node_type == PT_METHOD_CALL && !PT_IS_METHOD (node)
      && node->info.method_call.call_or_expr != PT_IS_CALL_STMT)
    {
      /* pt_evaluate_tree () calls it only in a trigger, and does not evaluate its arguments either */
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  return do_note_procedure (parser, node, arg, continue_walk);
}

/*
 * do_note_evaluated_privileges () - add the privileges of the queries and the procedures in the expressions of a statement
 *				     that the client evaluates to its list. They are translated only when they are reached,
 *				     and the privileges of a statement are decided when it starts
 *   return: none
 *   parser(in): with the list of the statement
 *   statement(in): compiled
 *   is_trigger(in): whether it is the condition or the action of a trigger
 */
void
do_note_evaluated_privileges (PARSER_CONTEXT * parser, PT_NODE * statement, bool is_trigger)
{
  const bool save_is_evaluating = parser->flag.is_evaluating_trigger_expression;
  const bool save_skip_auto_parameterize = parser->flag.is_skip_auto_parameterize;
  const unsigned save_view_has_sp_call = parser->flag.view_has_sp_call;

  if (pt_has_error (parser)
      || (statement->node_type != PT_EVALUATE && statement->node_type != PT_SET_SESSION_VARIABLES
	  && statement->node_type != PT_METHOD_CALL))
    {
      return;
    }

  parser->flag.is_evaluating_trigger_expression = is_trigger;
  parser->flag.is_skip_auto_parameterize = 1;
  if (statement->node_type == PT_METHOD_CALL)
    {
      (void) parser_walk_tree (parser, statement->info.method_call.arg_list, do_note_evaluated_query, NULL, NULL, NULL);
    }
  else
    {
      (void) parser_walk_leaves (parser, statement, do_note_evaluated_query, NULL, NULL, NULL);
    }
  parser->flag.is_evaluating_trigger_expression = save_is_evaluating;
  parser->flag.is_skip_auto_parameterize = save_skip_auto_parameterize;
  parser->flag.view_has_sp_call = save_view_has_sp_call;
}

/*
 * do_note_object_variable () - parser_walk_tree () function: add the class of each object a path of a session variable
 *				or a trigger's object goes through
 */
static PT_NODE *
do_note_object_variable (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_PRIVILEGE_LIST **list = (PT_PRIVILEGE_LIST **) arg;
  PT_NODE *const path = node;
  PT_NODE *root = node;

  if (node->node_type != PT_DOT_)
    {
      return node;
    }
  while (root != NULL && root->node_type == PT_DOT_)
    {
      root = root->info.dot.arg1;
    }
  if (root == NULL || root->node_type != PT_NAME
      || (root->info.name.meta_class != PT_PARAMETER && root->info.name.meta_class != PT_TRIGGER_OID))
    {
      return node;
    }
  *continue_walk = PT_LIST_WALK;

  if (*list == NULL)
    {
      *list = pt_copy_privilege_list (parser, parser->privileges);
    }
  /* *INDENT-OFF* */
  auto note_object = [&] (PT_NODE *object)
    {
      DB_VALUE value;
      DB_OBJECT *class_object;
      int save;

      db_make_null (&value);
      AU_SAVE_AND_DISABLE (save);
      (void) pt_eval_path_expr (parser, object, &value);
      AU_RESTORE (save);
      if (DB_VALUE_TYPE (&value) == DB_TYPE_OBJECT && db_get_object (&value) != NULL
	  && (class_object = db_get_class (db_get_object (&value))) != NULL)
	{
	  PT_PRIVILEGE_LIST *privileges = parser->privileges;

	  parser->privileges = *list;
	  mq_note_row_privileges (parser, class_object, DB_AUTH_SELECT, 0, NULL);
	  parser->privileges = privileges;
	}
      db_value_clear (&value);
    };
  /* *INDENT-ON* */

  for (; node->node_type == PT_DOT_; node = node->info.dot.arg1)
    {
      note_object (node->info.dot.arg1);
    }
  if (root->info.name.meta_class == PT_TRIGGER_OID && root->info.name.original != NULL
      && root->info.name.original[0] != '\0')
    {
      /* the name of a trigger object holds the first column of the path */
      PT_NODE object = *root;

      object.info.name.original = "";
      note_object (&object);
    }
  return path;
}

/*
 * do_find_named_privileges () - make the list of a statement that the client checks name the classes, the views and the
 *				 servers that have the names now, as the execution of the statement finds them
 *   return: error code
 *   list(in/out):
 */
static int
do_find_named_privileges (PT_PRIVILEGE_LIST * list)
{
  for (PT_PRIVILEGE * privilege = list != NULL ? list->first : NULL; privilege != NULL; privilege = privilege->next)
    {
      DB_OBJECT *object;

      if (privilege->name == NULL)
	{
	  continue;
	}
      object = privilege->kind == PT_PRIVILEGE_SERVER ? server_find_by_name (privilege->name)
	: db_find_class (privilege->name);
      if (object == NULL)
	{
	  if (er_errid () == ER_LC_UNKNOWN_CLASSNAME)
	    {
	      /* the execution reports it */
	      er_clear ();
	      continue;
	    }
	  return er_errid ();
	}
      if (!ws_is_same_object (object, privilege->object))
	{
	  privilege->object = object;
	  list->passed_in = 0;
	}
    }
  return NO_ERROR;
}

/*
 * do_check_statement_privileges () - before a statement runs without a plan of its own, have the server decide its
 *				      privileges
 *   return: error code, ER_QPROC_INVALID_XASLNODE if it refuses
 *   parser(in): with the list of the statement
 *   statement(in):
 *   checked(out): NULL unless it is the action or the condition of a trigger, the list that was decided, to give back
 *		   with pt_free_privilege_list () when it is not that of the parser
 */
int
do_check_statement_privileges (PARSER_CONTEXT * parser, PT_NODE * statement, PT_PRIVILEGE_LIST ** checked)
{
  PT_PRIVILEGE_LIST *with_objects = NULL;

  if (statement->xasl_id != NULL)
    {
      return NO_ERROR;
    }

  if (pt_is_checked_by_client (statement))
    {
      int error = query_refresh_privileges ();
      if (error == NO_ERROR)
	{
	  error = pt_check_ddl_privileges (parser, statement);
	}
      if (error == NO_ERROR)
	{
	  error = do_find_named_privileges (parser->privileges);
	}
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  if ((statement->node_type == PT_INSERT || statement->node_type == PT_UPDATE || statement->node_type == PT_DELETE
       || statement->node_type == PT_MERGE) && !query_is_list_passed (parser->privileges))
    {
      int error = do_note_procedures (parser, statement);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  (void) parser_walk_tree (parser, statement, do_note_object_variable, &with_objects, NULL, NULL);
  if (checked != NULL)
    {
      *checked = with_objects != NULL ? with_objects : parser->privileges;
      return query_check_privileges (*checked);
    }
  if (with_objects != NULL)
    {
      int error = query_check_privileges (with_objects);

      pt_free_privilege_list (parser, with_objects);
      return error;
    }
  return query_check_privileges (parser->privileges);
}
