/*************************************************************************\
* Copyright (c) 2018-2020 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 *
 *  based on code by Michael Davidsaver <mdavidsaver@ospreydcs.com>
 */

#ifndef DEVOPCUA_LINKPARSER_H
#define DEVOPCUA_LINKPARSER_H

#include <list>

#include <dbCommon.h>

#include "devOpcua.h"
#include "RecordConnector.h"

namespace DevOpcua {

static const char defaultElementDelimiter = '.';

bool getYesNo(const char c);

/**
 * @brief Split configuration string along delimiters into a list<string>.
 *
 * Delimiters at the beginning or end of the string or multiple delimiters in a row
 * generate empty list elements.
 *
 * @param str  string to split
 * @param delim  token delimiter
 *
 * @return  tokens in order of appearance as list<string>
 */
std::list<std::string> splitString(const std::string &str,
                                   const char delim = defaultElementDelimiter);

/**
 * @brief Split an iocsh option string ("key=value:key=value...") into options.
 *
 * Like splitString() with ':' as delimiter, but a colon that follows a value
 * consisting of a single letter and is followed by '/' or '\\' (a Windows path
 * with a drive letter, e.g. "sec-id=C:/ioc/credentials") does not split.
 *
 * @param str  option string to split
 *
 * @return  options in order of appearance as list<string>
 */
std::list<std::string> splitOptions(const std::string &str);

/**
 * @brief Parse a browse path string into a list of BrowsePathElements.
 *
 * Syntax (subset of the OPC UA relative path text format):
 * elements are separated by '/' (a leading '/' is optional),
 * each element is a BrowseName with an optional "<nsIndex>:" prefix,
 * '&' escapes the following character (e.g. "&/", "&:", "&&").
 *
 * @param str  browse path string
 *
 * @return  list of path elements
 * @throws std::runtime_error  on syntax errors
 */
std::list<BrowsePathElement> parseBrowsePath(const std::string &str);

/**
 * @brief Return a printable description of the node configuration of a link.
 */
std::string nodeSpecString(const linkInfo &info);

std::unique_ptr<linkInfo> parseLink(dbCommon *prec, const DBEntry &ent);

/**
 * @brief Parse the object node id of a method (opcuaMethod record OBJ field).
 *
 * Syntax: `[ns=<namespace_index>;]s=<string_identifier>`
 * or `[ns=<namespace_index>;]i=<numeric_identifier>`.
 * Without `ns=`, the namespace index of the method (info.namespaceIndex) is used.
 * Sets the object related members of info.
 *
 * @param str  node id string
 * @param info  link info to update
 * @throws std::runtime_error  on syntax errors
 */
void parseObjectNodeId(const std::string &str, linkInfo &info);

/**
 * @brief Format the object node id of a method (opcuaMethod record OBJ field).
 *
 * @param info  link info with the object node id
 * @return  node id string (`ns=<namespace_index>;s=<identifier>` or `...;i=<identifier>`)
 */
std::string objectNodeIdString(const linkInfo &info);

} // namespace DevOpcua

#endif // DEVOPCUA_LINKPARSER_H
