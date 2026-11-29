/*
   Copyright (c) 2026, Olaf Razzoli

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA */

/*
  Build without inhost.sql (CMake option LANG_PYTHON_INHOST_SQL=OFF, the
  default): see py_inhost_sql.h.
*/

#include "py_inhost_sql.h"


bool py_inhost_sql_add(PyObject *)
{
  return false;
}

st_mysql_sys_var *py_inhost_sql_sys_var()
{
  return nullptr;
}
