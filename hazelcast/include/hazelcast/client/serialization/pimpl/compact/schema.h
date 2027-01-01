
/*
 * Copyright (c) 2008-2025, Hazelcast, Inc. All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <unordered_map>
#include <string>
#include <vector>
#include <iosfwd>

#include "hazelcast/util/export.h"
#include "hazelcast/client/serialization/pimpl/compact/field_descriptor.h"

namespace hazelcast {
namespace client {
namespace serialization {
namespace pimpl {

class HAZELCAST_API schema
{
public:
    schema() = default;
    schema(
      std::string type_name,
      std::unordered_map<std::string, field_descriptor>&& field_definition_map);
    /**
     * @param field_names the names of all fields, in the order in which the
     * serializer of the type writes them
     */
    schema(
      std::string type_name,
      std::unordered_map<std::string, field_descriptor>&& field_definition_map,
      const std::vector<std::string>& field_names);
    schema(const schema&) = default;
    schema(schema&&) = default;
    schema& operator=(const schema&) = default;
    schema& operator=(schema&&) = default;
    /**
     * Not inline: every object_data_output and every data destroy a vector of
     * schemas, which is empty for all but the first object of a compact type.
     */
    ~schema();
    int64_t schema_id() const;
    size_t number_of_var_size_fields() const;
    size_t fixed_size_fields_length() const;
    const std::string& type_name() const;
    const std::unordered_map<std::string, field_descriptor>& fields() const;
    boost::optional<field_descriptor> get_field(
      const std::string& field_name) const;
    /**
     * A serializer names the fields of every object in the same order, so the
     * name is compared with the one that is expected next before the map is
     * searched.
     *
     * @param next the position of the expected field in the order of the
     * serializer: 0 for the first field of an object, and advanced here
     * @return nullptr if there is no field of this name
     */
    const field_descriptor* find_field(const std::string& field_name,
                                       size_t& next) const;

private:
    std::string type_name_;
    std::unordered_map<std::string, field_descriptor> field_definition_map_;
    std::vector<std::pair<std::string, field_descriptor>> fields_in_order_;
    size_t number_of_var_size_fields_{};
    size_t fixed_size_fields_length_{};
    int64_t schema_id_{};
};

bool HAZELCAST_API
operator==(const schema& x, const schema& y);

bool HAZELCAST_API
operator!=(const schema& x, const schema& y);

std::ostream HAZELCAST_API&
operator<<(std::ostream& os, const schema& schema);

} // namespace pimpl
} // namespace serialization
} // namespace client
} // namespace hazelcast
