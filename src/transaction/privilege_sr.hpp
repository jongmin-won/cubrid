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
// privilege_sr.hpp - the server's own judgement of the privileges a plan was compiled with
//

#ifndef _PRIVILEGE_SR_HPP_
#define _PRIVILEGE_SR_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif

#include "log_lsa.hpp"
#include "storage_common.h"
#include "thread_compat.hpp"

typedef struct log_tdes LOG_TDES;
struct xasl_privilege;

bool privilege_is_catalog (const OID *class_oid);
int privilege_note_update (THREAD_ENTRY *thread_p, const OID *class_oid, OID *oid, RECDES *old_recdes,
			   RECDES *new_recdes);
int privilege_note_class_update (THREAD_ENTRY *thread_p, const OID *class_oid, RECDES *new_recdes);
void privilege_note_delete (THREAD_ENTRY *thread_p, const OID *class_oid);
INT64 privilege_get_reduction_number ();
void privilege_move_reduction_number_on_commit (LOG_TDES *tdes);
int privilege_initialize (THREAD_ENTRY *thread_p);
bool privilege_is_changed_by_me (THREAD_ENTRY *thread_p, int n_privileges, const xasl_privilege *privileges);
int privilege_lock_classes (THREAD_ENTRY *thread_p, int n_privileges, const xasl_privilege *privileges);
void privilege_set_statement (THREAD_ENTRY *thread_p, INT64 statement);
bool privilege_note_passed (THREAD_ENTRY *thread_p, int n_privileges, const xasl_privilege *privileges, INT64 number);
INT64 privilege_get_passed_number (THREAD_ENTRY *thread_p);
bool privilege_is_passed (THREAD_ENTRY *thread_p, int n_privileges, const xasl_privilege *privileges, INT64 *number);
void privilege_forget_rolled_back (LOG_TDES *tdes, const LOG_LSA *savept_lsa);
void privilege_count_procedure (THREAD_ENTRY *thread_p, bool is_start);
int privilege_check (THREAD_ENTRY *thread_p, int n_privileges, const xasl_privilege *privileges, bool *has_privileges);
int privilege_check_list (THREAD_ENTRY *thread_p, int n_privileges, const xasl_privilege *privileges, bool *is_kept);
int privilege_get_granted (THREAD_ENTRY *thread_p, const OID *user, int type, const OID *object, int *bits);
char *privilege_pack_refused (THREAD_ENTRY *thread_p, char *ptr);

#endif // _PRIVILEGE_SR_HPP_
