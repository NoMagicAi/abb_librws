#include <gtest/gtest.h>

#include <abb_librws/rws_error.h>
#include <abb_librws/rws_subscription.h>

#include <Poco/Net/HTTPClientSession.h>
#include <Poco/Net/HTTPRequest.h>
#include <Poco/Net/HTTPRequestHandler.h>
#include <Poco/Net/HTTPRequestHandlerFactory.h>
#include <Poco/Net/HTTPResponse.h>
#include <Poco/Net/HTTPServer.h>
#include <Poco/Net/HTTPServerParams.h>
#include <Poco/Net/HTTPServerRequest.h>
#include <Poco/Net/HTTPServerResponse.h>
#include <Poco/Net/ServerSocket.h>
#include <Poco/Net/WebSocket.h>

#include <chrono>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>

namespace abb :: rws
{
    namespace
    {
        using Poco::Net::WebSocket;

        std::string const EMPTY_EVENT_MESSAGE {"<html><body><div><ul></ul></div></body></html>"};
        std::string const CLOSING_REASON {"Subscription expired"};

        /**
         * \brief What the fake RWS server does on the subscription WebSocket after it has sent the event message.
         */
        enum class ServerEnding
        {
            SEND_CLOSING_FRAME,
            CLOSE_CONNECTION,
            WAIT_UNTIL_CLIENT_CLOSES,
        };

        /**
         * \brief An RWS server on the loopback interface that accepts one subscription WebSocket, sends one event
         * message and ends the connection as \a ServerEnding says.
         */
        class FakeRwsSubscriptionServer
        {
        public:
            explicit FakeRwsSubscriptionServer(ServerEnding ending)
            : socket_ {Poco::Net::SocketAddress {"127.0.0.1", 0}}
            , server_ {new HandlerFactory {ending}, socket_, new Poco::Net::HTTPServerParams}
            {
                server_.start();
            }

            ~FakeRwsSubscriptionServer()
            {
                server_.stopAll(true);
            }

            unsigned short port() const
            {
                return socket_.address().port();
            }

        private:
            class Handler : public Poco::Net::HTTPRequestHandler
            {
            public:
                explicit Handler(ServerEnding ending)
                : ending_ {ending}
                {
                }

                void handleRequest(Poco::Net::HTTPServerRequest& request, Poco::Net::HTTPServerResponse& response) override
                {
                    WebSocket web_socket {request, response};
                    web_socket.sendFrame(EMPTY_EVENT_MESSAGE.data(), static_cast<int>(EMPTY_EVENT_MESSAGE.size()));

                    switch (ending_)
                    {
                        case ServerEnding::SEND_CLOSING_FRAME:
                            web_socket.shutdown(WebSocket::WS_ENDPOINT_GOING_AWAY, CLOSING_REASON);
                            break;
                        case ServerEnding::CLOSE_CONNECTION:
                            web_socket.close();
                            break;
                        case ServerEnding::WAIT_UNTIL_CLIENT_CLOSES:
                            waitUntilClientCloses(web_socket);
                            break;
                    }
                }

            private:
                static void waitUntilClientCloses(WebSocket& web_socket)
                {
                    char buffer[1024];
                    int flags = 0;
                    web_socket.setReceiveTimeout(Poco::Timespan {10, 0});
                    while (web_socket.receiveFrame(buffer, sizeof(buffer), flags) > 0
                        && (flags & WebSocket::FRAME_OP_BITMASK) != WebSocket::FRAME_OP_CLOSE)
                    {
                    }
                }

                ServerEnding ending_;
            };

            class HandlerFactory : public Poco::Net::HTTPRequestHandlerFactory
            {
            public:
                explicit HandlerFactory(ServerEnding ending)
                : ending_ {ending}
                {
                }

                Poco::Net::HTTPRequestHandler* createRequestHandler(Poco::Net::HTTPServerRequest const&) override
                {
                    return new Handler {ending_};
                }

            private:
                ServerEnding ending_;
            };

            Poco::Net::ServerSocket socket_;
            Poco::Net::HTTPServer server_;
        };

        class FakeSubscriptionManager : public SubscriptionManager
        {
        public:
            explicit FakeSubscriptionManager(unsigned short port)
            : port_ {port}
            {
            }

            WebSocket receiveSubscription(std::string const&) override
            {
                Poco::Net::HTTPClientSession session {"127.0.0.1", port_};
                Poco::Net::HTTPRequest request {Poco::Net::HTTPRequest::HTTP_GET, "/poll", Poco::Net::HTTPMessage::HTTP_1_1};
                Poco::Net::HTTPResponse response;
                return WebSocket {session, request, response};
            }

        private:
            unsigned short port_;
        };

        class FakeSubscriptionGroup : public AbstractSubscriptionGroup
        {
        public:
            std::string const& id() const noexcept override
            {
                return id_;
            }

            SubscriptionResources const& resources() const noexcept override
            {
                return resources_;
            }

            Poco::AutoPtr<Poco::XML::Document> updateResources(SubscriptionResources const&) override
            {
                throw std::logic_error {"FakeSubscriptionGroup does not update resources"};
            }

            SubscriptionReceiver receive() const override
            {
                throw std::logic_error {"FakeSubscriptionGroup does not open a WebSocket"};
            }

            void close() override
            {
            }

            void detach() noexcept override
            {
            }

        private:
            std::string id_ {"1"};
            SubscriptionResources resources_;
        };

        /**
         * \brief A SubscriptionReceiver connected to a fake RWS server, which has already received the event message.
         */
        struct SubscriptionConnection
        {
            explicit SubscriptionConnection(ServerEnding ending)
            : server {ending}
            , manager {server.port()}
            , receiver {manager, group}
            {
                EXPECT_TRUE(receiver.waitForEvent());
            }

            FakeRwsSubscriptionServer server;
            FakeSubscriptionManager manager;
            FakeSubscriptionGroup group;
            SubscriptionReceiver receiver;
        };
    }


    TEST(SubscriptionReceiverTest, throwsWithTheStatusAndReasonWhenTheServerSendsAClosingFrame)
    {
        SubscriptionConnection connection {ServerEnding::SEND_CLOSING_FRAME};

        try
        {
            connection.receiver.waitForEvent();
            FAIL() << "waitForEvent() did not throw";
        }
        catch (ConnectionClosedError const& error)
        {
            EXPECT_NE(std::string {error.what()}.find("status code 1001 and reason \"" + CLOSING_REASON + "\""),
                      std::string::npos) << error.what();
        }
    }


    TEST(SubscriptionReceiverTest, throwsWhenTheServerClosesTheConnection)
    {
        SubscriptionConnection connection {ServerEnding::CLOSE_CONNECTION};

        EXPECT_THROW(connection.receiver.waitForEvent(), ConnectionClosedError);
    }


    TEST(SubscriptionReceiverTest, returnsFalseWhenShutDownWhileWaiting)
    {
        SubscriptionConnection connection {ServerEnding::WAIT_UNTIL_CLIENT_CLOSES};
        auto waiting = std::async(std::launch::async, [&connection] { return connection.receiver.waitForEvent(); });
        std::this_thread::sleep_for(std::chrono::milliseconds {100});

        connection.receiver.shutdown();

        EXPECT_FALSE(waiting.get());
    }
}
