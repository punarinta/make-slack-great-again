#include "app/model/store.h"
#include "screens/shell/context_menus_model.h"
#include "support/test.h"

using namespace model;
using namespace shell;

TEST("context_menus_model: canManageWorkspace -- admin with a URL") {
    Store s;
    User  me;
    me.id          = "U1";
    me.admin       = true;
    s.me           = s.addUser(me);
    s.workspaceUrl = "https://lumen.slack.com/";
    CHECK(canManageWorkspace(s));
}

TEST("context_menus_model: canManageWorkspace -- owner with a URL") {
    Store s;
    User  me;
    me.id          = "U1";
    me.owner       = true;
    s.me           = s.addUser(me);
    s.workspaceUrl = "https://lumen.slack.com/";
    CHECK(canManageWorkspace(s));
}

TEST("context_menus_model: canManageWorkspace -- neither admin nor owner") {
    Store s;
    User  me;
    me.id          = "U1";
    s.me           = s.addUser(me);
    s.workspaceUrl = "https://lumen.slack.com/";
    CHECK(!canManageWorkspace(s));
}

TEST("context_menus_model: canManageWorkspace -- kNoUser") {
    Store s;
    s.workspaceUrl = "https://lumen.slack.com/";
    CHECK(!canManageWorkspace(s));
}

TEST("context_menus_model: canManageWorkspace -- admin but empty workspaceUrl") {
    Store s;
    User  me;
    me.id    = "U1";
    me.admin = true;
    s.me     = s.addUser(me);
    CHECK(!canManageWorkspace(s));
}
