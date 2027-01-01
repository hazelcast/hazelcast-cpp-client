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

#include <algorithm>

#include <unordered_map>
#include <boost/thread/future.hpp>
#include <boost/version.hpp>

#include "hazelcast/client/serialization/serialization.h"
#include "hazelcast/client/protocol/ClientMessage.h"
#include "hazelcast/client/entry_view.h"
#include "hazelcast/client/map/impl/nearcache/near_cache_fill.h"
#include "hazelcast/client/map/impl/nearcache/near_cache_write.h"
#include "hazelcast/client/spi/impl/invocation_anchor.h"
#include "hazelcast/client/spi/impl/invocation_result.h"
#include "hazelcast/client/serialization/pimpl/lookup_key.h"
#include "hazelcast/util/read_section.h"

namespace hazelcast {
namespace client {
namespace connection {
class Connection;
}
namespace spi {
class ClientContext;
namespace impl {
class ClientPartitionServiceImpl;
}
} // namespace spi
typedef std::vector<
  std::pair<serialization::pimpl::data, serialization::pimpl::data>>
  EntryVector;

namespace proxy {
/**
 * This base proxy can perform serialization and invocation related operations.
 */
class HAZELCAST_API SerializingProxy
{
public:
    template<typename T>
    boost::future<void> to_void_future(boost::future<T> message_future)
    {
        return give_out(message_future.then(
          boost::launch::sync, [](boost::future<T> f) { f.get(); }));
    }

    static boost::future<void> to_void_future(boost::future<void> future)
    {
        return future;
    }

protected:
    SerializingProxy(spi::ClientContext& context,
                     const std::string& object_name);

    /// The pointer counts its reference on the anchor of this thread: all calls
    /// of the client would share one count otherwise
    std::shared_ptr<util::hz_thread_pool> user_executor() const
    {
        return { invocation_anchors_->of_this_thread(), user_executor_ };
    }

    /// For a future which Boost made. The others, and the ready ones below,
    /// need nothing. @see spi::impl::on_user_executor
    template<typename T>
    boost::future<T> give_out(boost::future<T> future) const
    {
        return spi::impl::on_user_executor(std::move(future), user_executor());
    }

    template<typename T>
    boost::future<T> ready_future(T value) const
    {
        return spi::impl::ready_future(std::move(value), user_executor());
    }

    /// For a small value, @see spi::impl::ready_future_of_thread
    template<typename T>
    boost::future<T> ready_future_of_thread(T value) const
    {
        return spi::impl::ready_future_of_thread(
          std::move(value),
          invocation_anchors_->of_this_thread(),
          user_executor_);
    }

    boost::future<void> ready_void_future() const
    {
        return spi::impl::ready_void_future(user_executor());
    }

    boost::future<protocol::ClientMessage> invoke(
      protocol::ClientMessage& request);

    boost::future<protocol::ClientMessage> invoke_on_connection(
      protocol::ClientMessage& request,
      std::shared_ptr<connection::Connection> connection);

    boost::future<protocol::ClientMessage> invoke_on_partition(
      protocol::ClientMessage& request,
      int partition_id);

    boost::future<protocol::ClientMessage> invoke_on_key_owner(
      protocol::ClientMessage& request,
      const serialization::pimpl::data& key_data);

    void invoke_on_key_owner(
      protocol::ClientMessage& request,
      const serialization::pimpl::data& key_data,
      const boost::shared_ptr<spi::impl::invocation_result>& result);

    void invoke(protocol::ClientMessage& request,
                const boost::shared_ptr<spi::impl::invocation_result>& result);

    void invoke_on_partition(
      protocol::ClientMessage& request,
      int partition_id,
      const boost::shared_ptr<spi::impl::invocation_result>& result);

    void invoke_on_member(
      protocol::ClientMessage& request,
      boost::uuids::uuid uuid,
      const boost::shared_ptr<spi::impl::invocation_result>& result);

    void invoke_on_connection(
      protocol::ClientMessage& request,
      std::shared_ptr<connection::Connection> connection,
      const boost::shared_ptr<spi::impl::invocation_result>& result);

    /// The four below give the five routes one name, for invoke_and_decode
    void invoke(protocol::ClientMessage& request,
                int partition_id,
                const boost::shared_ptr<spi::impl::invocation_result>& result)
    {
        invoke_on_partition(request, partition_id, result);
    }

    void invoke(protocol::ClientMessage& request,
                const serialization::pimpl::data& key,
                const boost::shared_ptr<spi::impl::invocation_result>& result)
    {
        invoke_on_key_owner(request, key, result);
    }

    void invoke(protocol::ClientMessage& request,
                const boost::uuids::uuid& member,
                const boost::shared_ptr<spi::impl::invocation_result>& result)
    {
        invoke_on_member(request, member, result);
    }

    using near_cache_write = map::impl::nearcache::near_cache_write;

    /// Like the ones above, for a request which writes to the keys of write
    template<typename... Target>
    void invoke_write(
      protocol::ClientMessage& request,
      const near_cache_write& write,
      const boost::shared_ptr<spi::impl::invocation_result>& result,
      const Target&... target)
    {
        auto observer = write.before(result);
        write.invalidate_after([&]() { invoke(request, target..., observer); });
    }

    void invoke(protocol::ClientMessage& request,
                const near_cache_write& write,
                const boost::shared_ptr<spi::impl::invocation_result>& result)
    {
        invoke_write(request, write, result);
    }

    void invoke(protocol::ClientMessage& request,
                const near_cache_write& write,
                const serialization::pimpl::data& key,
                const boost::shared_ptr<spi::impl::invocation_result>& result)
    {
        invoke_write(request, write, result, key);
    }

    void invoke(protocol::ClientMessage& request,
                const std::shared_ptr<connection::Connection>& connection,
                const boost::shared_ptr<spi::impl::invocation_result>& result)
    {
        invoke_on_connection(request, connection, result);
    }

    boost::future<protocol::ClientMessage> invoke_on_member(
      protocol::ClientMessage& request,
      boost::uuids::uuid uuid);

    int get_partition_id(const serialization::pimpl::data& key);

    template<typename T>
    serialization::pimpl::data to_data(const T* object)
    {
        return serialization_service_.template to_data<T>(object);
    }

    template<typename T>
    serialization::pimpl::data to_data(const T& object)
    {
        return to_data<T>(&object);
    }

    /**
     * @param data null for no value
     * @return a future which has the object, or the exception of its
     * deserialization
     */
    template<typename T>
    boost::future<boost::optional<T>> to_ready_future(
      const serialization::pimpl::data* data)
    {
        // A thread keeps no more than this
        constexpr size_t largest_kept = 16 * 1024;
        try {
            if (std::is_base_of<serialization::builtin_serializer,
                                serialization::hz_serializer<T>>::value &&
                data && data->total_size() <= largest_kept) {
                return ready_future_of_thread(to_object<T>(data));
            }
            return ready_future(to_object<T>(data));
        } catch (...) {
            return spi::impl::exceptional_future<boost::optional<T>>(
              boost::current_exception(), user_executor());
        }
    }

    template<typename T>
    inline boost::future<boost::optional<T>> to_object(
      boost::future<boost::optional<serialization::pimpl::data>> f)
    {
        // The proxy of a CP data structure can be gone when the call ends
        auto& service = serialization_service_;
        return then_optional(
          std::move(f),
          [&service](
            boost::future<boost::optional<serialization::pimpl::data>> f) {
              return service.template to_object<T>(f.get().get_ptr());
          });
    }

    template<typename T>
    boost::future<boost::optional<T>> to_object(
      boost::future<serialization::pimpl::data> f)
    {
        auto& service = serialization_service_;
        return then_optional(
          std::move(f),
          [&service](boost::future<serialization::pimpl::data> f) {
              return service.template to_object<T>(f.get());
          });
    }

    template<typename T>
    boost::future<boost::optional<T>> to_object(
      boost::future<std::unique_ptr<serialization::pimpl::data>> f)
    {
        auto& service = serialization_service_;
        return then_optional(
          std::move(f),
          [&service](
            boost::future<std::unique_ptr<serialization::pimpl::data>> f) {
              return service.template to_object<T>(f.get());
          });
    }

    template<typename K, typename V>
    inline boost::future<boost::optional<entry_view<K, V>>>
    invoke_and_get_entry_view(protocol::ClientMessage request,
                              const serialization::pimpl::data& key)
    {
        // The decoder may run after the proxy is destroyed
        auto& serialization_service = serialization_service_;
        return invoke_and_decode<boost::optional<entry_view<K, V>>>(
          [&serialization_service](protocol::ClientMessage& response) {
              auto dataView =
                response
                  .get_first_optional_var_sized_field<map::data_entry_view>();
              if (!dataView) {
                  return boost::optional<entry_view<K, V>>();
              }
              return boost::make_optional(entry_view<K, V>(
                serialization_service.template to_object<K>(dataView->get_key())
                  .value(),
                serialization_service
                  .template to_object<V>(dataView->get_value())
                  .value(),
                dataView->get_cost(),
                dataView->get_creation_time(),
                dataView->get_expiration_time(),
                dataView->get_hits(),
                dataView->get_last_access_time(),
                dataView->get_last_stored_time(),
                dataView->get_last_update_time(),
                dataView->get_version()));
          },
          request,
          key);
    }

    template<typename T>
    std::vector<serialization::pimpl::data> to_data_collection(
      const std::vector<T>& elements)
    {
        std::vector<serialization::pimpl::data> dataCollection;
        dataCollection.reserve(elements.size());
        for (const auto& e : elements) {
            dataCollection.push_back(to_data(e));
        }
        return dataCollection;
    }

    template<typename K, typename V>
    EntryVector to_data_entries(const std::unordered_map<K, V>& m)
    {
        EntryVector entries;
        entries.reserve(m.size());
        for (const auto& e : m) {
            entries.emplace_back(to_data<K>(e.first), to_data<V>(e.second));
        }
        return entries;
    }

    /**
     * The three functions below decode the response directly into the returned
     * future, without a continuation: the thread which receives the response
     * wakes the caller up itself.
     */
    template<typename T>
    boost::future<T> invoke_and_get_future(protocol::ClientMessage& request)
    {
        auto result = make_result<T>();
        invoke(request, result);
        return spi::impl::future_of(std::move(result));
    }

    template<typename T>
    boost::future<T> invoke_and_get_future(protocol::ClientMessage& request,
                                           int partition_id)
    {
        auto result = make_result<T>();
        invoke_on_partition(request, partition_id, result);
        return spi::impl::future_of(std::move(result));
    }

    template<typename T>
    boost::future<T> invoke_and_get_future(
      protocol::ClientMessage& request,
      const serialization::pimpl::data& key)
    {
        auto result = make_result<T>();
        invoke_on_key_owner(request, key, result);
        return spi::impl::future_of(std::move(result));
    }

protected:
    /**
     * f.then(boost::launch::sync, func) for a func that returns an optional.
     *
     * Since Boost 1.91 a future that is completed with an empty optional by
     * then(), make_ready_future() or promise::set_value() is ready but has no
     * value: these assign the optional to an optional of it, which now leaves
     * the outer one empty. Its get() fails an assertion, or is undefined
     * without assertions. promise::emplace() does not assign.
     */
    template<typename T, typename F>
    static auto then_optional(boost::future<T> f, F func)
      -> boost::future<decltype(func(std::move(f)))>
    {
#if BOOST_VERSION < 109100
        return f.then(boost::launch::sync, std::move(func));
#else
        boost::promise<decltype(func(std::move(f)))> promise;
        auto result = promise.get_future();
        f.then(boost::launch::sync,
               [func = std::move(func),
                promise = std::move(promise)](boost::future<T> f) mutable {
                   try {
                       promise.emplace(func(std::move(f)));
                   } catch (...) {
                       promise.set_exception(boost::current_exception());
                   }
               });
        return result;
#endif
    }

    /**
     * Invokes the request and decodes the response with the decoder directly
     * into the returned future. The request is routed by the target, a key or
     * a partition id; without a target it goes to any member.
     *
     * The decoder may run after the proxy is destroyed, so it must not use the
     * proxy. It does not run after the client is destroyed, so it may use what
     * the client owns.
     */
    template<typename R, typename Decoder, typename... Target>
    boost::future<R> invoke_and_decode(Decoder decoder,
                                       protocol::ClientMessage& request,
                                       const Target&... target)
    {
        auto result = spi::impl::make_decoded_result<R, Decoder>(
          std::move(decoder), invocation_anchors_->guard_of_this_thread());
        invoke(request, target..., result);
        return spi::impl::future_of(std::move(result));
    }

    /**
     * Like invoke_and_decode, for a request which may change any entry: the
     * near cache is cleared when it is sent, and again before the future is
     * ready.
     *
     * @param near_cache null if there is none
     */
    template<typename R, typename Decoder>
    boost::future<R> invoke_and_clear(
      const std::shared_ptr<near_cache_write::near_cache_type>& near_cache,
      Decoder decoder,
      protocol::ClientMessage& request)
    {
        if (!near_cache) {
            return invoke_and_decode<R>(std::move(decoder), request);
        }
        using clearing_decoder =
          map::impl::nearcache::near_cache_clearing_decoder<Decoder>;
        auto result = spi::impl::make_decoded_result<R>(
          clearing_decoder{ near_cache, std::move(decoder) },
          invocation_anchors_->guard_of_this_thread());
        try {
            invoke(
              request,
              boost::make_shared<map::impl::nearcache::near_cache_clear_result>(
                near_cache, result));
        } catch (...) {
            near_cache->clear();
            throw;
        }
        near_cache->clear();
        return spi::impl::future_of(std::move(result));
    }

    /**
     * Invokes the request whose response is a nullable serialized object, and
     * deserializes the response directly into the returned future.
     */
    template<typename T, typename... Target>
    boost::future<boost::optional<T>> invoke_and_get_object(
      protocol::ClientMessage request,
      const Target&... target)
    {
        // The decoder may run after the proxy is destroyed
        auto& serialization_service = serialization_service_;
        auto decoder =
          [&serialization_service](protocol::ClientMessage& response) {
              auto value = response.get_first_optional_var_sized_bytes();
              return value ? serialization_service.template to_object<T>(*value)
                           : boost::none;
          };
        return invoke_and_decode<boost::optional<T>>(
          std::move(decoder), request, target...);
    }

    /// Appends the objects of the response to elements
    template<typename T, typename... Target>
    boost::future<size_t> invoke_and_drain(std::vector<T>& elements,
                                           protocol::ClientMessage request,
                                           const Target&... target)
    {
        // The decoder may run after the proxy is destroyed
        auto& serialization_service = serialization_service_;
        auto decoder = [&serialization_service,
                        &elements](protocol::ClientMessage& response) {
            size_t count = 0;
            response.for_each_item([&](boost::span<const byte> item) {
                elements.push_back(std::move(
                  serialization_service.template to_object<T>(item).value()));
                ++count;
            });
            return count;
        };
        return invoke_and_decode<size_t>(
          spi::impl::caller_changer<decltype(decoder)>{ std::move(decoder) },
          request,
          target...);
    }

    /**
     * For a request of one page of a paging predicate. The response has the
     * keys or the values of the page, and the anchors, which the predicate
     * needs for the next request.
     */
    template<typename T, typename K, typename V>
    boost::future<std::vector<T>> invoke_and_get_page(
      protocol::ClientMessage request,
      query::paging_predicate<K, V>& predicate)
    {
        // The decoder may run after the proxy is destroyed
        auto& serialization_service = serialization_service_;
        auto decoder = [&serialization_service,
                        &predicate](protocol::ClientMessage& response) {
            std::vector<T> result;
            response.for_each_item([&](boost::span<const byte> item) {
                result.push_back(std::move(
                  serialization_service.template to_object<T>(item).value()));
            });
            predicate.set_anchor_data_list(
              response.get<query::anchor_data_list>());
            return result;
        };
        return invoke_and_decode<std::vector<T>>(
          spi::impl::caller_changer<decltype(decoder)>{ std::move(decoder) },
          request);
    }

    /// Like invoke_and_get_page, for the entries of the page
    template<typename K, typename V>
    boost::future<std::vector<std::pair<K, V>>> invoke_and_get_entry_page(
      protocol::ClientMessage request,
      query::paging_predicate<K, V>& predicate)
    {
        // The decoder may run after the proxy is destroyed
        auto& serialization_service = serialization_service_;
        auto decoder = [&serialization_service,
                        &predicate](protocol::ClientMessage& response) {
            std::vector<std::pair<K, V>> result;
            response.for_each_entry([&](boost::span<const byte> key,
                                        boost::span<const byte> value) {
                auto k = serialization_service.template to_object<K>(key);
                auto v = serialization_service.template to_object<V>(value);
                result.emplace_back(std::move(k.value()), std::move(v.value()));
            });
            predicate.set_anchor_data_list(
              response.get<query::anchor_data_list>());
            return result;
        };
        return invoke_and_decode<std::vector<std::pair<K, V>>>(
          spi::impl::caller_changer<decltype(decoder)>{ std::move(decoder) },
          request);
    }

    using near_cache_fill = map::impl::nearcache::near_cache_fill;

    template<typename K>
    using is_number_key =
      std::integral_constant<bool,
                             std::is_same<K, int16_t>::value ||
                               std::is_same<K, int32_t>::value ||
                               std::is_same<K, int64_t>::value>;

    /**
     * Gets the value of a key of a structure with a near cache.
     *
     * @param find finds a lookup_key in the near cache, see NearCache::find
     * @param request called with the data of a key which the near cache does
     * not have; returns the future of its value
     */
    template<typename K, typename V, typename Find, typename Request>
    boost::future<boost::optional<V>> get_through_near_cache(const K& key,
                                                             Find find,
                                                             Request request)
    {
        return get_through_near_cache<V>(
          key, find, request, is_number_key<K>());
    }

    /**
     * Looks a key up in the near cache of a structure, without a future.
     * @param find as for get_through_near_cache
     * @return none if the near cache does not have the key, and also if it
     * keeps that the key has no value: as in the Java client, a read of many
     * keys then asks the member
     */
    template<typename V, typename K, typename Find>
    boost::optional<V> find_in_near_cache(const K& key, Find find)
    {
        return find_in_near_cache<V>(key, find, is_number_key<K>());
    }

    template<typename K>
    static const K& copy_of_key(const K& key, std::true_type)
    {
        return key;
    }

    /// For a key that can only be moved
    template<typename K>
    K copy_of_key(const K& key, std::false_type)
    {
        return std::move(to_object<K>(to_data(key)).value());
    }

    /// Like invoke_and_get_object; the value also goes into the near cache
    template<typename T>
    boost::future<boost::optional<T>> invoke_and_fill_near_cache(
      near_cache_fill fill,
      protocol::ClientMessage request,
      const serialization::pimpl::data& key)
    {
        return invoke_and_decode<boost::optional<T>>(
          map::impl::nearcache::near_cache_fill_decoder<T>(
            std::move(fill), serialization_service_),
          request,
          key);
    }

    /**
     * For an operation that has something to do when its outcome arrives, even
     * if the caller does not read the future.
     *
     * @param on_response makes the value from the response; must not block
     * @param on_exception makes the value from a boost::exception_ptr or
     * throws; may block
     * @see spi::impl::handled_invocation_result
     */
    template<typename R,
             typename OnResponse,
             typename OnException,
             typename... Target>
    boost::future<R> invoke_and_handle(OnResponse on_response,
                                       OnException on_exception,
                                       protocol::ClientMessage& request,
                                       const Target&... target)
    {
        auto result = spi::impl::make_handled_result<R>(
          std::move(on_response), std::move(on_exception));
        auto future = spi::impl::future_of(result);
        invoke(request, target..., result);
        return future;
    }

    /**
     * Like invoke_and_get_object, for a response which is a list of serialized
     * objects, none of them null.
     */
    template<typename T, typename... Target>
    boost::future<std::vector<T>> invoke_and_get_object_vector(
      protocol::ClientMessage request,
      const Target&... target)
    {
        // The decoder may run after the proxy is destroyed
        auto& serialization_service = serialization_service_;
        auto decoder =
          [&serialization_service](protocol::ClientMessage& response) {
              std::vector<T> result;
              response.for_each_item([&](boost::span<const byte> item) {
                  result.push_back(std::move(
                    serialization_service.template to_object<T>(item).value()));
              });
              return result;
          };
        return invoke_and_decode<std::vector<T>>(
          std::move(decoder), request, target...);
    }

    /**
     * Like invoke_and_get_object_vector, for a response which is a list of
     * entries. Neither the keys nor the values are null.
     */
    template<typename K, typename V, typename... Target>
    boost::future<std::vector<std::pair<K, V>>> invoke_and_get_entry_vector(
      protocol::ClientMessage request,
      const Target&... target)
    {
        // The decoder may run after the proxy is destroyed
        auto& serialization_service = serialization_service_;
        auto decoder = [&serialization_service](
                         protocol::ClientMessage& response) {
            std::vector<std::pair<K, V>> result;
            response.for_each_entry([&](boost::span<const byte> key,
                                        boost::span<const byte> value) {
                auto k = serialization_service.template to_object<K>(key);
                auto v = serialization_service.template to_object<V>(value);
                result.emplace_back(std::move(k.value()), std::move(v.value()));
            });
            return result;
        };
        return invoke_and_decode<std::vector<std::pair<K, V>>>(
          std::move(decoder), request, target...);
    }

    /// The decoder may run after the proxy is destroyed
    template<typename K, typename V>
    auto object_map_decoder()
    {
        auto& serialization_service = serialization_service_;
        return [&serialization_service](protocol::ClientMessage& response) {
            std::unordered_map<K, boost::optional<V>> result;
            response.for_each_entry(
              [&](boost::span<const byte> key, boost::span<const byte> value) {
                  auto k = serialization_service.template to_object<K>(key);
                  result.emplace(
                    std::move(k.value()),
                    serialization_service.template to_object<V>(value));
              });
            return result;
        };
    }

    /**
     * Like invoke_and_get_entry_vector, for a response with one entry per key,
     * whose value may be null.
     */
    template<typename K, typename V, typename... Target>
    boost::future<std::unordered_map<K, boost::optional<V>>>
    invoke_and_get_object_map(protocol::ClientMessage request,
                              const Target&... target)
    {
        return invoke_and_decode<std::unordered_map<K, boost::optional<V>>>(
          object_map_decoder<K, V>(), request, target...);
    }

    template<typename T>
    static boost::future<boost::optional<T>> decode_optional_var_sized(
      boost::future<protocol::ClientMessage> f)
    {
        return then_optional(
          std::move(f), [](boost::future<protocol::ClientMessage> f) {
              auto msg = f.get();
              return msg.get_first_optional_var_sized_field<T>();
          });
    }

    template<typename T>
    typename std::enable_if<std::is_trivial<T>::value, boost::future<T>>::
      type static decode(boost::future<protocol::ClientMessage> f)
    {
        return f.then(boost::launch::sync,
                      [](boost::future<protocol::ClientMessage> f) {
                          auto msg = f.get();
                          return msg.get_first_fixed_sized_field<T>();
                      });
    }

    template<typename T>
    typename std::enable_if<!std::is_trivial<T>::value, boost::future<T>>::
      type static decode(boost::future<protocol::ClientMessage> f)
    {
        return f.then(boost::launch::sync,
                      [](boost::future<protocol::ClientMessage> f) {
                          auto msg = f.get();
                          return *msg.get_first_var_sized_field<T>();
                      });
    }

    /// Reads the value from the response; needs nothing of the client
    template<typename T>
    struct response_decoder
    {
        T operator()(protocol::ClientMessage& response) const
        {
            return decode(response, std::is_void<T>(), std::is_trivial<T>());
        }

    private:
        static void decode(protocol::ClientMessage&,
                           std::true_type,
                           std::false_type)
        {
        }

        static T decode(protocol::ClientMessage& response,
                        std::false_type,
                        std::true_type)
        {
            return response.get_first_fixed_sized_field<T>();
        }

        static T decode(protocol::ClientMessage& response,
                        std::false_type,
                        std::false_type)
        {
            return *response.get_first_var_sized_field<T>();
        }
    };

    template<typename T>
    boost::shared_ptr<
      spi::impl::decoded_invocation_result<T, response_decoder<T>>>
    make_result()
    {
        return spi::impl::make_decoded_result<T, response_decoder<T>>(
          response_decoder<T>(), nullptr);
    }

    serialization::pimpl::SerializationService& serialization_service_;
    spi::impl::ClientPartitionServiceImpl& partition_service_;
    std::string object_name_;
    spi::ClientContext& client_context_;
    // The proxy may be used after the client is destroyed
    std::shared_ptr<spi::impl::invocation_anchors> invocation_anchors_;
    /// Every anchor keeps it alive
    util::hz_thread_pool* user_executor_;

private:
    /// For a key which is a number: a hit makes no data of it
    template<typename V, typename K, typename Find, typename Request>
    boost::future<boost::optional<V>> get_through_near_cache(const K& key,
                                                             Find& find,
                                                             Request& request,
                                                             std::true_type)
    {
        boost::future<boost::optional<V>> value;
        if (get_near_cached(
              serialization_service_.to_lookup_key(key), find, value)) {
            return value;
        }
        return request(to_data(key));
    }

    template<typename V, typename K, typename Find, typename Request>
    boost::future<boost::optional<V>> get_through_near_cache(const K& key,
                                                             Find& find,
                                                             Request& request,
                                                             std::false_type)
    {
        auto key_data = to_data(key);
        boost::future<boost::optional<V>> value;
        if (get_near_cached(
              serialization::pimpl::lookup_key(key_data), find, value)) {
            return value;
        }
        return request(key_data);
    }

    template<typename V, typename K, typename Find>
    boost::optional<V> find_in_near_cache(const K& key,
                                          Find& find,
                                          std::true_type)
    {
        return find_near_cached<V>(serialization_service_.to_lookup_key(key),
                                   find);
    }

    template<typename V, typename K, typename Find>
    boost::optional<V> find_in_near_cache(const K& key,
                                          Find& find,
                                          std::false_type)
    {
        auto key_data = to_data(key);
        return find_near_cached<V>(serialization::pimpl::lookup_key(key_data),
                                   find);
    }

    template<typename V, typename Find>
    boost::optional<V> find_near_cached(
      const serialization::pimpl::lookup_key& key,
      Find& find)
    {
        std::shared_ptr<serialization::pimpl::data> data;
        {
            util::read_section section;
            const std::shared_ptr<serialization::pimpl::data>* cached =
              find(key);
            if (!cached) {
                return boost::none;
            }
            // Decoded outside the section, as in get_near_cached
            data = *cached;
        }
        return to_object<V>(data.get());
    }

    /// @return whether the near cache has the key; then value is set
    template<typename V, typename Find>
    bool get_near_cached(const serialization::pimpl::lookup_key& key,
                         Find& find,
                         boost::future<boost::optional<V>>& value)
    {
        std::shared_ptr<serialization::pimpl::data> data;
        {
            util::read_section section;
            const std::shared_ptr<serialization::pimpl::data>* cached =
              find(key);
            if (!cached) {
                return false;
            }
            if (std::is_base_of<serialization::builtin_serializer,
                                serialization::hz_serializer<V>>::value) {
                value = to_ready_future<V>(cached->get());
                return true;
            }
            // A serializer of the user may take long: runs outside the section
            data = *cached;
        }
        value = to_ready_future<V>(data.get());
        return true;
    }

    template<typename T>
    typename std::enable_if<
      std::is_same<char*, typename std::remove_cv<T>::type>::value,
      boost::optional<std::string>>::
      type inline to_object(const serialization::pimpl::data& data)
    {
        return to_object<std::string>(data);
    }

    template<typename T>
    typename std::enable_if<
      std::is_array<T>::value &&
        std::is_same<typename std::remove_all_extents<T>::type, char>::value,
      boost::optional<std::string>>::
      type inline to_object(const serialization::pimpl::data& data)
    {
        return to_object<std::string>(data);
    }

    template<typename T>
    inline boost::optional<T> to_object(const serialization::pimpl::data& data)
    {
        return serialization_service_.template to_object<T>(data);
    }

    template<typename T>
    inline boost::optional<T> to_object(const serialization::pimpl::data* data)
    {
        if (!data) {
            return boost::none;
        } else {
            return to_object<T>(*data);
        }
    }

    template<typename T>
    inline boost::optional<T> to_object(
      std::unique_ptr<serialization::pimpl::data>&& data)
    {
        return to_object<T>(data.get());
    }

    template<typename T>
    inline boost::optional<T> to_object(
      std::unique_ptr<serialization::pimpl::data>& data)
    {
        return to_object<T>(data.get());
    }

    template<typename T>
    inline boost::optional<T> to_object(
      const boost::optional<serialization::pimpl::data>& data)
    {
        return to_object<T>(data.get_ptr());
    }
};

template<>
boost::future<boost::optional<serialization::pimpl::data>> HAZELCAST_API
SerializingProxy::invoke_and_get_future(protocol::ClientMessage& request);

template<>
boost::future<boost::optional<serialization::pimpl::data>> HAZELCAST_API
SerializingProxy::invoke_and_get_future(protocol::ClientMessage& request,
                                        int partition_id);

template<>
boost::future<boost::optional<serialization::pimpl::data>> HAZELCAST_API
SerializingProxy::invoke_and_get_future(protocol::ClientMessage& request,
                                        const serialization::pimpl::data& key);

} // namespace proxy
} // namespace client
} // namespace hazelcast
