// Disposable check: field-specific Glaze customization, without a generic field reader.
#include <glaze/json/custom.hpp>
#include <glaze/reflection/get_name.hpp>
#include <iostream>
#include "common/json/json_access.h"
#include "common/registry/registry_scripts.h"
using E=vinput::script::EnvSpec;
template<> struct glz::meta<E> {
 static constexpr auto take=[](E& e,const glz::json_t& value){
   e.required=value.is_boolean() && value.get_boolean();
 };
 static constexpr auto value=object(&E::name,glz::get_name<&E::required>(),glz::custom<take,&E::required>);
};
int main(){
 for(std::string s:{R"({"name":"OK","required":true})",R"({"name":"K","required":1})",R"({"name":"K","required":"yes"})",R"({"name":"K","required":null,"future":42})",R"({"na\u006de":"K","required":true})"}){
   E e{};
   auto ec=glz::read<glz::opts{.error_on_unknown_keys=false}>(e,s);
   std::cout<<"custom "<<s<<" read="<<!ec<<" output="<<glz::write_json(e).value_or("error")<<'\n';
 }
}
