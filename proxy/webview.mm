#include "transport.h"
#import <WebKit/WebKit.h>
#import <Network/Network.h>
#import <objc/runtime.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace {
std::atomic<unsigned> webviews{0};
char store_port;
}

@interface WKWebView (RobloxProxy)
- (instancetype)roblox_initWithFrame:(NSRect)frame configuration:(WKWebViewConfiguration *)configuration;
@end

@implementation WKWebView (RobloxProxy)
- (instancetype)roblox_initWithFrame:(NSRect)frame configuration:(WKWebViewConfiguration *)configuration {
    if (@available(macOS 14.0, *)) {
        WKWebsiteDataStore *store=configuration.websiteDataStore;
        unsigned port=proxy::start();
        // The data store communicates this proxy to WebKit's separate network
        // process. Configure it before creating the view or loading any page.
        if (![objc_getAssociatedObject(store,&store_port) isEqual:@(port)]) {
            char service[16];std::snprintf(service,sizeof(service),"%u",port?port:9);
            nw_endpoint_t endpoint=nw_endpoint_create_host("127.0.0.1",service);
            nw_proxy_config_t config=nw_proxy_config_create_socksv5(endpoint);
            nw_proxy_config_set_failover_allowed(config,false);
            store.proxyConfigurations=@[config];
            objc_setAssociatedObject(store,&store_port,@(port),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        webviews.fetch_add(1,std::memory_order_relaxed);
        const char *debug=std::getenv("ROBLOX_PROXY_DEBUG");
        if(debug && !std::strcmp(debug,"1")) {
            const char message[]="[RobloxProxy] WebKit view configured to use the SOCKS broker.\n";
            ::write(STDERR_FILENO,message,sizeof(message)-1);
        }
    } else {
        [NSException raise:NSInternalInconsistencyException format:@"Roblox's proxied webview requires macOS 14 or later"];
    }
    return [self roblox_initWithFrame:frame configuration:configuration];
}
@end

__attribute__((constructor)) static void initialize_webview_proxy() {
    Method original=class_getInstanceMethod(WKWebView.class,@selector(initWithFrame:configuration:));
    Method replacement=class_getInstanceMethod(WKWebView.class,@selector(roblox_initWithFrame:configuration:));
    method_exchangeImplementations(original,replacement);
}

extern "C" unsigned proxy_webview_count() {return webviews.load(std::memory_order_relaxed);}
