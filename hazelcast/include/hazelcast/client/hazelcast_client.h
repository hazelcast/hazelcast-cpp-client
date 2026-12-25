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

#include <boost/utility/string_view.hpp>

#include "hazelcast/client/impl/hazelcast_client_instance_impl.h"
#include "hazelcast/client/flake_id_generator.h"
#include "hazelcast/client/iexecutor_service.h"
#include "hazelcast/client/itopic.h"
#include "hazelcast/client/pn_counter.h"
#include "hazelcast/client/reliable_topic.h"
#include "hazelcast/client/replicated_map.h"

namespace hazelcast {
namespace client {
class hazelcast_client;
}

/**
 * Constructs a hazelcastClient with default configurations.
 */
boost::future<client::hazelcast_client> HAZELCAST_API
new_client();

/**
 * Constructs a hazelcast_client with given config.
 * @param config client configuration to start the client with
 */
boost::future<client::hazelcast_client> HAZELCAST_API
new_client(client::client_config config);

namespace client {
/*
 * You can use native C++ Client to connect to hazelcast nodes and make almost
 * all operations that a node does. Different from nodes, clients do not hold
 * data.
 *
 * Some of features of C++ Clients are:
 * * Access to distributed data structures like IMap, IQueue, MultiMap, ITopic
 * etc... For complete list see the classes extending DistributedObject
 * * Access to transactional distributed data structures like TransactionalMap,
 * TransactionalQueue etc...
 * * Ability to add cluster listeners to a cluster and entry/item listeners to
 * distributed data structures.
 * @see MembershipListener, IMap#add_entry_listener , IQueue#add_item_listener
 * etc .
 * * C++ Client is smart by default, which means that it knows where the data is
 * and asks directly to correct node. Note that you can turn this feature off (
 * client_config#setSmart), if you don't want your clients to connect every
 * node.
 *
 * Our C++ client is completely open source and the source code is freely
 * available at https://github.com/hazelcast/hazelcast-cpp-client . Please feel
 * free to contribute. You can join our community at
 * https://hazelcastcommunity.slack.com/channels/cpp-client where you can find
 * answers to your questions.
 */
class HAZELCAST_API hazelcast_client
{
    friend class spi::ClientContext;

public:
    friend boost::future<hazelcast_client> hazelcast::new_client();

    friend boost::future<hazelcast_client> hazelcast::new_client(
      hazelcast::client::client_config config);

    /**
     * Destroys this copy. The last copy shuts the client down.
     *
     * An object taken from the client, such as a map, may be kept longer than
     * the client. Its calls then fail with
     * exception::hazelcast_client_not_active, as after shutdown(). A few end
     * otherwise: an SQL statement fails with sql::hazelcast_sql_exception, some
     * calls of the CP subsystem and of a transaction throw another exception,
     * and a call that needs no member succeeds. Until it is destroyed, such an
     * object keeps memory of the client: about 70 KB and the client
     * configuration.
     *
     * A lifecycle or membership listener must not capture an object of the
     * client that it is added to. The client keeps the listener and the object
     * keeps the client, so the memory of the client is never freed.
     */
    virtual ~hazelcast_client();

    /**
     * A copy shares the client with the object that it was made from. The
     * client is shut down when the last copy is destroyed.
     */
    hazelcast_client(const hazelcast_client& other);

    hazelcast_client& operator=(const hazelcast_client& other);

    /**
     * Takes the client over from \p other. After that \p other may only be
     * destroyed or assigned to. The future of new_client() gives its client
     * away like this, and so it keeps no copy of it.
     */
    hazelcast_client(hazelcast_client&& other) noexcept;

    hazelcast_client& operator=(hazelcast_client&& other) noexcept;

    /**
     * Returns the name of this client instance.
     *
     * @return name of this client instance
     */
    const std::string& get_name() const;

    /**
     *
     * @tparam T type of the distributed object
     * @param name name of the distributed object.
     * @returns distributed object
     */
    template<typename T>
    boost::shared_future<std::shared_ptr<T>> get_distributed_object(
      const std::string& name)
    {
        return client_impl_->get_distributed_object<T>(name);
    }

    /**
     *
     * Returns the distributed map instance with the specified name.
     *
     * @tparam K key type
     * @tparam V value type
     * @param name name of the distributed map
     * @return distributed map instance with the specified name
     */
    boost::shared_future<std::shared_ptr<imap>> get_map(const std::string& name)
    {
        return client_impl_->get_distributed_object<imap>(name);
    }

    /**
     * Returns the distributed multimap instance with the specified name.
     *
     * @param name name of the distributed multimap
     * @return distributed multimap instance with the specified name
     */
    boost::shared_future<std::shared_ptr<multi_map>> get_multi_map(
      const std::string& name)
    {
        return client_impl_->get_distributed_object<multi_map>(name);
    }

    boost::shared_future<std::shared_ptr<replicated_map>> get_replicated_map(
      const std::string& name)
    {
        return client_impl_->get_distributed_object<replicated_map>(name);
    }

    /**
     * Returns the distributed queue instance with the specified name.
     *
     * @param name name of the distributed queue
     * @return distributed queue instance with the specified name
     */
    boost::shared_future<std::shared_ptr<iqueue>> get_queue(
      const std::string& name)
    {
        return client_impl_->get_distributed_object<iqueue>(name);
    }

    /**
     * Returns the distributed set instance with the specified name.
     * Set is ordered unique set of entries. similar to std::unordered_set
     *
     * @param name name of the distributed set
     * @return distributed set instance with the specified name
     */
    boost::shared_future<std::shared_ptr<iset>> get_set(const std::string& name)
    {
        return client_impl_->get_distributed_object<iset>(name);
    }

    /**
     * Returns the distributed list instance with the specified name.
     * List is ordered set of entries. similar to std::vector
     *
     * @param name name of the distributed list
     * @return distributed list instance with the specified name
     */
    boost::shared_future<std::shared_ptr<ilist>> get_list(
      const std::string& name)
    {
        return client_impl_->get_distributed_object<ilist>(name);
    }

    /**
     * Returns the distributed topic instance with the specified name.
     *
     * @param name name of the distributed topic
     * @return distributed topic instance with the specified name
     */
    boost::shared_future<std::shared_ptr<itopic>> get_topic(
      const std::string& name)
    {
        return client_impl_->get_distributed_object<itopic>(name);
    };

    /**
     * Returns the distributed topic instance with the specified name.
     *
     * @param name name of the distributed topic
     * @return distributed topic instance with the specified name
     */
    boost::shared_future<std::shared_ptr<reliable_topic>> get_reliable_topic(
      const std::string& name)
    {
        return client_impl_->get_distributed_object<reliable_topic>(name);
    }

    /**
     * Returns a generator that creates a cluster-wide unique IDs. Generated IDs
     * are {@code long} primitive values and are k-ordered (roughly ordered).
     * IDs are in the range from {@code 0} to {@code Long.MAX_VALUE}. <p> The
     * IDs contain timestamp component and a node ID component, which is
     * assigned when the member joins the cluster. This allows the IDs to be
     * ordered and unique without any coordination between members, which makes
     * the generator safe even in split-brain scenario (for caveats,
     * {@link
     * com.hazelcast.internal.cluster.ClusterService#getMemberListJoinVersion()
     * see here}). <p> For more details and caveats, see class documentation for
     * {@link flake_id_generator}. <p>
     *
     * @param name name of the {@link flake_id_generator}
     * @return flake_id_generator for the given name
     */
    boost::shared_future<std::shared_ptr<flake_id_generator>>
    get_flake_id_generator(const std::string& name)
    {
        return client_impl_->get_distributed_object<flake_id_generator>(name);
    }

    /**
     * Obtain a {@link pn_counter} with the given
     * name.
     * <p>
     * The PN counter can be used as a counter with strong eventual consistency
     * guarantees - if operations to the counters stop, the counter values
     * of all replicas that can communicate with each other should eventually
     * converge to the same value.
     *
     * @param name the name of the PN counter
     * @return a {@link pn_counter}
     */
    boost::shared_future<std::shared_ptr<pn_counter>> get_pn_counter(
      const std::string& name)
    {
        return client_impl_->get_distributed_object<pn_counter>(name);
    }

    /**
     * Returns the distributed ringbuffer instance with the specified name.
     *
     * @param name name of the distributed ringbuffer
     * @return distributed ringbuffer instance with the specified name
     */
    boost::shared_future<std::shared_ptr<ringbuffer>> get_ringbuffer(
      const std::string& name)
    {
        return client_impl_->get_distributed_object<ringbuffer>(name);
    }

    /**
     * Creates or returns the distributed executor service for the given name.
     * Executor service enables you to run your <tt>Runnable</tt>s and
     * <tt>Callable</tt>s on the Hazelcast cluster. <p> <p><b>Note:</b> Note
     * that it doesn't support {@code invokeAll/Any} and doesn't have standard
     * shutdown behavior</p>
     *
     * @param name name of the executor service
     * @return the distributed executor service for the given name
     */
    boost::shared_future<std::shared_ptr<iexecutor_service>>
    get_executor_service(const std::string& name)
    {
        return client_impl_->get_distributed_object<iexecutor_service>(name);
    }

    /**
     *
     * @return configuration of this Hazelcast client.
     */
    client_config& get_client_config();

    /**
     * Creates a new transaction_context associated with the current thread
     * using default options.
     *
     * @return new transaction_context
     */
    transaction_context new_transaction_context();

    /**
     * Creates a new transaction_context associated with the current thread with
     * given options.
     *
     * @param options options for this transaction
     * @return new transaction_context
     */
    transaction_context new_transaction_context(
      const transaction_options& options);

    /**
     * Returns the Cluster that connected Hazelcast instance is a part of.
     * Cluster interface allows you to add listener for membership
     * events and learn more about the cluster.
     *
     * @return cluster
     */
    cluster& get_cluster();

    /**
     * Returns the local endpoint which this HazelcastInstance belongs to.
     * <p>
     *
     * @return the local enpoint which this client belongs to
     * @see Client
     */
    local_endpoint get_local_endpoint() const;

    /**
     * Add listener to listen lifecycle events.
     *
     * Warning 1: If listener should do a time consuming operation, off-load the
     * operation to another thread. otherwise it will slow down the system.
     *
     * Warning 2: Do not make a call to hazelcast. It can cause deadlock.
     *
     * @param lifecycleListener Listener object
     */
    boost::uuids::uuid add_lifecycle_listener(
      lifecycle_listener&& lifecycle_listener);

    /**
     * Remove lifecycle listener
     * @param lifecycleListener
     * @return true if removed successfully
     */
    bool remove_lifecycle_listener(const boost::uuids::uuid& registration_id);

    /**
     * Shuts down this hazelcast_client.
     *
     * The shutdown runs on another thread. Wait for the returned future before
     * the application exits, otherwise the shutdown may still be running at
     * exit.
     *
     * @return a future that becomes ready when the shutdown is complete.
     */
    boost::future<void> shutdown();

    /**
     * Returns the lifecycle service for this instance.
     * <p>
     * LifecycleService allows you to shutdown this HazelcastInstance and listen
     * for the lifecycle events.
     *
     * @return the lifecycle service for this instance
     */
    spi::lifecycle_service& get_lifecycle_service();

    /**
     *
     * @return the CP subsystem that offers a set of in-memory linearizable data
     * structures
     */
    cp::cp_subsystem& get_cp_subsystem();

    /**
     *
     * @return a service to execute distributed SQL queries.
     */
    sql::sql_service& get_sql();

private:
    hazelcast_client();

    explicit hazelcast_client(client_config config);

    std::shared_ptr<impl::hazelcast_client_instance_impl> client_impl_;
};

/**
 * @return the version of the client
 */
const boost::string_view HAZELCAST_API
version();

} // namespace client
} // namespace hazelcast
