import system;
AsyncRequest request = system.async_create();
void Got(bool ok, string response)
{
    print("HTTP status " .. request.status_code());
    print(ok .. " " .. response);
}
request.get(5000, "https://example.com/", Got);
if (!request.wait()) print("request did not complete");
request.close();
