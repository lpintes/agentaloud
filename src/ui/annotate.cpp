#include "ui/annotate.h"

#include <oleacc.h>

namespace ui {
namespace {

const MSAAPROPID kAnnotated[] = {PROPID_ACC_ROLE, PROPID_ACC_NAME};

IAccPropServices* PropServices() {
  IAccPropServices* services = nullptr;
  CoCreateInstance(CLSID_AccPropServices, nullptr, CLSCTX_INPROC_SERVER,
                   IID_IAccPropServices, reinterpret_cast<void**>(&services));
  return services;
}

}  // namespace

void AnnotateGrouping(HWND window, const std::wstring& name) {
  IAccPropServices* services = PropServices();
  if (services == nullptr) return;
  // Zeroed rather than VariantInit, which is the same thing and would pull
  // in oleaut32 for one call.
  VARIANT role = {};
  role.vt = VT_I4;
  role.lVal = ROLE_SYSTEM_GROUPING;
  services->SetHwndProp(window, OBJID_CLIENT, CHILDID_SELF, PROPID_ACC_ROLE,
                        role);
  services->SetHwndPropStr(window, OBJID_CLIENT, CHILDID_SELF, PROPID_ACC_NAME,
                           name.c_str());
  services->Release();
}

void ClearAnnotation(HWND window) {
  if (IAccPropServices* services = PropServices()) {
    services->ClearHwndProps(window, OBJID_CLIENT, CHILDID_SELF,
                             const_cast<MSAAPROPID*>(kAnnotated),
                             ARRAYSIZE(kAnnotated));
    services->Release();
  }
}

}  // namespace ui
